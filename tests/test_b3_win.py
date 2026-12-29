#!/usr/bin/env python3
"""tools/b3_win.py without game data: the settings file rules, the dump layouts, the junctions and the program switch.

The program switch is what makes the picture book work: program 0 exits with 86 after writing relaunch.txt
("0 1": start program 1) and its user channel, program 1 must get that channel as its launch parameter and return
the same way. Here the game is a stand-in (subprocess.run replaced), so the loop is checked without building it.
"""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))

FAILED = []


def check(ok, what):
    if not ok:
        FAILED.append(what)
        print(f'FAIL: {what}')


def eq(got, want, what):
    check(got == want, f'{what}: got {got!r}, want {want!r}')


def fresh(tmp):
    os.environ['B3_WIN_ROOT'] = str(Path(tmp) / 'win')
    sys.modules.pop('b3_win', None)
    import b3_win
    return b3_win


def test_conf_env():
    with tempfile.TemporaryDirectory() as tmp:
        w = fresh(tmp)
        conf = Path(tmp) / 'b3.conf'
        conf.write_text('resolution=1920x1080  # window\nfullscreen=1\nmute=0\npad_deadzone=0\nfps_cap=\n'
                        'NX_HANDHELD=1\nbad key=1\nfsr=off\n', encoding='utf-8')
        env = w.conf_env(conf)
        eq(env.get('NX_RESOLUTION'), '1920x1080', 'key=value becomes NX_KEY, comment dropped')
        eq(env.get('NX_FULLSCREEN'), '1', 'a switch')
        check('NX_MUTE' not in env, '0 turns a switch off')
        eq(env.get('NX_PAD_DEADZONE'), '0', '0 is a value for the pad settings')
        check('NX_FPS_CAP' not in env and 'NX_FSR' not in env, 'empty and off unset')
        eq(env.get('NX_HANDHELD'), '1', 'an NX_ name is kept as it is')
        check(not any(k.startswith('NX_BAD') for k in env), 'a bad key is ignored')


def test_dump_layouts():
    with tempfile.TemporaryDirectory() as tmp:
        w = fresh(tmp)
        a = Path(tmp) / 'a'
        (a / 'ExeFS').mkdir(parents=True)
        (a / 'RomFS').mkdir()
        exefs, romfs = w.dump_layout(a, 'b3')
        eq((exefs.name, romfs.name), ('ExeFS', 'RomFS'), 'ExeFS/RomFS')
        b = Path(tmp) / 'b'
        (b / 'romfs').mkdir(parents=True)
        (b / 'main').write_bytes(b'')
        exefs, romfs = w.dump_layout(b, 'prog1')
        eq(exefs, b, 'program 1 extracted with its ExeFS files beside romfs/')
        try:
            w.dump_layout(Path(tmp) / 'nothing', 'b3')
            check(False, 'a folder without exefs/romfs is refused')
        except w.SetupError:
            pass


def test_junctions():
    with tempfile.TemporaryDirectory() as tmp:
        w = fresh(tmp)
        t1, t2 = Path(tmp) / 't1', Path(tmp) / 't2'
        t1.mkdir(), t2.mkdir()
        (t1 / 'file').write_text('x')
        link = Path(tmp) / 'run' / 'analysis'
        w.junction(link, t1)
        check((link / 'file').exists(), 'the link reaches its target')
        w.junction(link, t2)
        check(not (link / 'file').exists() and (t1 / 'file').exists(), 'a link of ours is retargeted, not followed')
        real = Path(tmp) / 'real'
        real.mkdir()
        (real / 'save').write_text('keep')
        try:
            w.junction(real, t1)
            check(False, 'a real directory in the way is refused')
        except w.SetupError:
            pass
        check((real / 'save').exists(), 'and left alone')


def test_program_switch():
    with tempfile.TemporaryDirectory() as tmp:
        w = fresh(tmp)
        b3, p1 = w.data_roots()
        for exe in (w.WIN / f'build/b3/bayonetta3{w.EXE}', w.WIN / f'build/prog1/bayonetta3prog1{w.EXE}'):
            exe.parent.mkdir(parents=True)
            exe.write_bytes(b'')
        b3.mkdir(parents=True), p1.mkdir(parents=True)
        os.environ['B3_CONFIG'] = str(Path(tmp) / 'b3.conf')  # created from the template; never the real one
        calls = []

        def fake_run(argv, env=None, cwd=None):
            root = Path(env['NX_DATA_ROOT'])
            eq(Path(env['NX_SETTINGS_FILE']).name, 'b3.conf', 'the game is told where the panel saves')
            calls.append((Path(argv[0]).name, root.name, (root / 'launch_parameter.txt').read_bytes()
                          if (root / 'launch_parameter.txt').exists() else None))
            if len(calls) == 1:  # program 0: the book
                (root / 'relaunch.txt').write_text('0 1\r\n')  # Windows text mode
                (root / 'user_channel.bin').write_bytes(b'P' * 32)
                return subprocess.CompletedProcess(argv, 86)
            if len(calls) == 2:  # program 1: the prologue's end
                (root / 'relaunch.txt').write_text('0 0\n')
                (root / 'user_channel.bin').write_bytes(b'back')
                return subprocess.CompletedProcess(argv, 86)
            return subprocess.CompletedProcess(argv, 0)

        real_run = w.subprocess.run
        w.subprocess.run = fake_run
        try:
            rc = w.main(['play'])
        finally:
            w.subprocess.run = real_run
            os.environ.pop('B3_CONFIG', None)
        check((Path(tmp) / 'b3.conf').exists(), 'a missing settings file is created from the template')
        eq(rc, 0, 'the last program exits normally')
        eq([c[:2] for c in calls], [(f'bayonetta3{w.EXE}', 'b3'), (f'bayonetta3prog1{w.EXE}', 'prog1'),
                                    (f'bayonetta3{w.EXE}', 'b3')], 'program 0 -> 1 -> 0, each in its own data root')
        eq(calls[1][2], b'P' * 32, 'program 1 gets program 0 user channel')
        eq(calls[2][2], b'back', 'program 0 gets program 1 user channel back')
        check(not (b3 / 'relaunch.txt').exists(), 'relaunch.txt is consumed')


def test_data_step_and_relink():
    with tempfile.TemporaryDirectory() as tmp:
        w = fresh(tmp)
        dump = Path(tmp) / 'dump'
        (dump / 'exefs').mkdir(parents=True)
        (dump / 'exefs/main').write_bytes(b'M' * 10)
        (dump / 'romfs/sub').mkdir(parents=True)
        (dump / 'romfs/sub/a.pkz').write_bytes(b'A' * 100)
        settings = {'dump': str(dump)}
        eq(w.local_layout(settings, 'b3')[1], dump / 'romfs', 'before the data step the dump is read')
        w.step_data(settings, None)
        here = w.WIN / 'data/b3'
        eq((here / 'romfs/sub/a.pkz').read_bytes(), b'A' * 100, 'romfs file brought in')
        eq(os.stat(here / 'romfs/sub/a.pkz').st_nlink, 2, 'same drive: a hard link, no extra space')
        check((dump / 'romfs/sub/a.pkz').exists(), 'link mode leaves the dump whole')
        eq(w.local_layout(settings, 'b3'), (here / 'exefs', here / 'romfs'), 'later steps read the local copy')
        w.step_data(settings, None)  # done: nothing to redo
        check(w.load(here / 'complete.json', {})['romfs']['files'] == 1, 'the marker counts the files')
        for d in ('cpu/b3/analysis', 'shaders/b3/spirv'):
            (w.WIN / d).mkdir(parents=True)
        check(not w.links_ok(settings), 'no data roots yet')
        w.step_link(settings, None)
        check(w.links_ok(settings), 'linked data roots are in order')
        # a junction left pointing elsewhere (as after moving the folder) is found and made again
        w.junction(w.WIN / 'run/b3/extract/romfs', dump / 'romfs')
        check(not w.links_ok(settings), 'a data root that points outside is noticed')
        w.step_link(settings, None)
        check(w.links_ok(settings), 'relinked')


def test_update_plan():
    with tempfile.TemporaryDirectory() as tmp:
        w = fresh(tmp)
        same = {s: {'fingerprint': w.fingerprint(s)} for s in w.FINGERPRINTED}
        eq([s for s, _ in w.update_plan(same)], ['hooks', 'patches', 'build', 'link'], 'unchanged tools: hooks, patches, build, link')
        changed = dict(same, cpu={'fingerprint': 'old'})
        eq([s for s, _ in w.update_plan(changed)], ['cpu', 'patches', 'build', 'link'], 'changed recompiler: cpu again')
        legacy = {'cpu': {}, 'shaders': {}}
        eq([s for s, _ in w.update_plan(legacy)], ['hooks', 'patches', 'build', 'link'], 'no fingerprint yet: kept')
        check('recomp/b3_hooks.py' in w.NOT_FINGERPRINTED, 'hook table changes do not regenerate')


def test_program1_added_after_setup():
    import argparse
    with tempfile.TemporaryDirectory() as tmp:
        w = fresh(tmp)
        dump = Path(tmp) / 'dump'
        for d in ('exefs', 'romfs'):
            (dump / d).mkdir(parents=True)
        w.save(w.SETTINGS, {'dump': str(dump)})
        w.save(w.STATE, {s: {'at': 'before'} for s in w.STEPS})
        ran = []
        for s in w.STEPS:
            setattr(w, f'step_{s}', (lambda name: lambda *args: ran.append(name))(s))
        args = argparse.Namespace(dump=None, program1=None, tool=None, only=None, from_step=None, status=False,
                                  data=None, jobs=0)
        w.setup(args)
        eq(ran, [], 'a finished setup without program 1 does nothing')
        (dump / 'program1/exefs').mkdir(parents=True)
        (dump / 'program1/romfs').mkdir(parents=True)
        w.setup(args)
        # The shaders run beside cpu and build (setup's `beside`), so only the set is fixed, and link comes last.
        eq(sorted(ran), sorted(w.STEPS[w.STEPS.index('verify'):]),
           'program1/ appearing in the dump makes verify .. link run again')
        check(ran[-1] == 'link' and ran.index('cpu') < ran.index('build'), 'link last, build after cpu')
        check(w.load(w.SETTINGS, {}).get('program1', '').endswith('program1'), 'program 1 recorded')
        ran.clear()
        w.setup(args)
        eq(ran, [], 'and once made, nothing again')


def test_config_crlf_sha256():
    """Issue #26: Windows git checkout with CRLF line endings in config/*.json must not fail SHA256 validation."""
    import prepare_bayonetta3
    src_cfg = ROOT / 'config' / 'bayonetta3-1.2.0.json'
    src_ref = ROOT / 'config' / 'upstream-bayonetta3-1.2.0.json'
    with tempfile.TemporaryDirectory() as tmp:
        td = Path(tmp)
        (td / 'bayonetta3-1.2.0.json').write_bytes(src_cfg.read_bytes().replace(b'\r\n', b'\n').replace(b'\n', b'\r\n'))
        (td / 'upstream-bayonetta3-1.2.0.json').write_bytes(
            src_ref.read_bytes().replace(b'\r\n', b'\n').replace(b'\n', b'\r\n'))
        loaded = prepare_bayonetta3.load_config(td / 'bayonetta3-1.2.0.json')
        eq(loaded['version'], '1.2.0', 'CRLF config + upstream archive still loads')


def test_build_jobs_and_parallel_shaders_policy():
    """Issue #26: default build concurrency is capped by RAM and shaders run beside only at >= 16 GB."""
    with tempfile.TemporaryDirectory() as tmp:
        w = fresh(tmp)
        eq(w.build_jobs(jobs=4, cores=16, mem_gb=8), 4, 'explicit --jobs overrides RAM cap')
        eq(w.build_jobs(jobs=0, cores=8, mem_gb=8), 2, '8 GB caps jobs to 2')
        eq(w.build_jobs(jobs=0, cores=8, mem_gb=12), 5, '12 GB caps jobs to 5')
        eq(w.build_jobs(jobs=0, cores=16, mem_gb=16, shaders_running=False), 8, '16 GB caps 16-core host to 8')
        eq(w.build_jobs(jobs=0, cores=16, mem_gb=16, shaders_running=True), 6, 'reserves cores while shaders run')
        eq(w.build_jobs(jobs=0, cores=16, mem_gb=32, shaders_running=True), 12, '32 GB reserves 4 of 16 cores')
        eq(w.build_jobs(jobs=0, cores=4, mem_gb=0), 4, 'unknown RAM falls back to core count')

        old_serial = os.environ.pop('B3_SERIAL', None)
        try:
            check(not w.can_run_shaders_beside(mem_gb=8), '8 GB stays serial')
            check(not w.can_run_shaders_beside(mem_gb=12), '12 GB stays serial')
            check(w.can_run_shaders_beside(mem_gb=16), '16 GB runs shaders in parallel')
            os.environ['B3_SERIAL'] = '1'
            check(not w.can_run_shaders_beside(mem_gb=32), 'B3_SERIAL=1 forces serial')
        finally:
            if old_serial is None:
                os.environ.pop('B3_SERIAL', None)
            else:
                os.environ['B3_SERIAL'] = old_serial


def test_run_progress_streaming():
    """run(..., progress=...) records full output in the log while forwarding periodic ticks without 'done'."""
    with tempfile.TemporaryDirectory() as tmp:
        w = fresh(tmp)
        log = Path(tmp) / 'setup.log'
        ticks = []
        orig_say = w.say
        w.say = ticks.append
        try:
            script = (
                'print("[0/2] Re-checking globbed directories...")\n'
                'print("[1/712] Building CXX object CMakeFiles/game_main.dir/code_000.cpp.obj")\n'
                'print("[2/712] Building CXX object CMakeFiles/game_main.dir/code_001.cpp.obj")\n'
                'print("[20/712] Building CXX object CMakeFiles/game_main.dir/code_019.cpp.obj")\n'
                'print("[711/712] Linking CXX executable bayonetta3.exe")\n'
            )
            w.run([sys.executable, '-c', script], log=log, progress=w._build_progress('b3'))
            w.run([sys.executable, '-c', 'print("  emitted 4000/55094 functions (20s)\\ndone: 401 files, handled 10, unhandled 0 (30s)")'],
                  log=log, progress=w._cpu_progress('b3'))
        finally:
            w.say = orig_say
        logged = log.read_text(encoding='utf-8')
        check('[2/712]' in logged and '[711/712]' in logged, 'full ninja output preserved in log')
        check(any('[1/712]' in t for t in ticks) and any('[20/712]' in t for t in ticks), 'periodic ninja ticks streamed')
        check(not any('[2/712]' in t for t in ticks), 'non-interval ninja steps stay quiet')
        check(any('Linking CXX executable bayonetta3.exe' in t for t in ticks), 'link step streamed')
        check(any('emitted 4000/55094' in t for t in ticks), 'cpu emitted tick streamed')
        check(any('module finished (401 files' in t for t in ticks), 'cpu module finish reworded away from done')
        # None of the progress ticks may look like `step: done ...` to launcher _task_line
        for t in ticks:
            rest = t.split(': ', 1)[1] if ': ' in t else ''
            check(not rest.startswith('done'), f'progress tick must not start with done: {t}')


def test_android_setup_preserves_zero_jobs():
    """On Android, setup() must pass jobs=0 through to step_build so build_android() uses its own phone RAM heuristic."""
    import argparse
    with tempfile.TemporaryDirectory() as tmp:
        w = fresh(tmp)
        dump = Path(tmp) / 'dump'
        (dump / 'exefs').mkdir(parents=True)
        (dump / 'romfs').mkdir(parents=True)
        seen_jobs = []
        for s in w.STEPS:
            if s == 'build':
                w.step_build = lambda settings, log, jobs: seen_jobs.append(jobs)
            else:
                setattr(w, f'step_{s}', lambda *args: None)
        w.memory_gb = lambda: 8.0
        args = argparse.Namespace(dump=str(dump), program1=None, tool=None, only='build', from_step=None,
                                  status=False, data=None, jobs=0)
        w.ANDROID = True
        w.setup(args)
        eq(seen_jobs, [0], 'Android setup passes jobs=0 to step_build')
        w.ANDROID = False
        w.setup(args)
        eq(seen_jobs, [0, 2], 'desktop 8 GB setup passes RAM-capped build_jobs (2) to step_build')


def test_bundled_ffmpeg_bin_on_path():
    """Bundled toolset/bin/ffmpeg(.exe) is exposed as found['bin'] and prepended to PATH in play()."""
    with tempfile.TemporaryDirectory() as tmp:
        old_ts = os.environ.get('B3_TOOLSET')
        ts = Path(tmp) / 'toolset'
        (ts / 'bin').mkdir(parents=True)
        exe_name = 'ffmpeg.exe' if os.name == 'nt' else 'ffmpeg'
        (ts / 'bin' / exe_name).write_bytes(b'')
        os.environ['B3_TOOLSET'] = str(ts)
        try:
            w = fresh(tmp)
            found = w.tools({})
            eq(found.get('bin'), ts / 'bin', 'tools() locates bundled toolset/bin when ffmpeg is present')
            exe = w.WIN / f'build/b3/bayonetta3{w.EXE}'
            exe.parent.mkdir(parents=True)
            exe.write_bytes(b'')
            (w.WIN / 'run/b3').mkdir(parents=True)
            os.environ['B3_CONFIG'] = str(Path(tmp) / 'b3.conf')
            seen_path = []
            real_run = w.subprocess.run
            w.subprocess.run = lambda argv, env=None, cwd=None: (
                seen_path.append(env.get('PATH', '')), subprocess.CompletedProcess(argv, 0))[1]
            try:
                w.main(['play'])
            finally:
                w.subprocess.run = real_run
                os.environ.pop('B3_CONFIG', None)
            check(seen_path and seen_path[0].startswith(str(ts / 'bin')),
                  f'play() prepends toolset/bin to PATH: {seen_path}')
        finally:
            if old_ts is None:
                os.environ.pop('B3_TOOLSET', None)
            else:
                os.environ['B3_TOOLSET'] = old_ts


def main():
    tests = [v for k, v in sorted(globals().items()) if k.startswith('test_') and callable(v)]
    for test in tests:
        test()
    if FAILED:
        print(f'b3_win: {len(FAILED)} failure(s)')
        return 1
    print(f'b3_win: {len(tests)} tests ok')
    return 0


if __name__ == '__main__':
    sys.exit(main())
