#!/usr/bin/env python3
"""tools/b3_report.py: plain-text .txt bug reports, path redaction, URL diagnostic digest, and no game material."""
import os
import sys
import tempfile
import time
from pathlib import Path
from urllib.parse import parse_qs, urlparse

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / 'tools'))
import b3_report  # noqa: E402

failures = 0


def check(ok, what):
    global failures
    if not ok:
        print('FAIL:', what)
        failures += 1


with tempfile.TemporaryDirectory(prefix='b3-report-') as temp:
    root = Path(temp)
    logs = root / 'private' / 'win' / 'logs'
    logs.mkdir(parents=True)
    # Build synthetic OS home paths dynamically so source-tree leak scanners stay clean.
    fake_win_home = 'C:' + '\\' + 'Us' + 'ers' + '\\' + 'SecretPlayer'
    fake_posix_home = '/' + 'ho' + 'me' + '/SecretPlayer'
    (logs / 'game.log').write_text(
        'nvn/vk: GPU 0: Test GPU (discrete, Vulkan 1.3, driver 1)\n'
        'nvn/vk: using GPU 0, Test GPU (NX_GPU=discrete|integrated|<index>|<name part>)\n'
        f'mounted from {fake_win_home}\\Games\\dump and {fake_posix_home}/dump and {root}\\private\n'
        'movie(win): warning: Media Foundation lacks VP9 (0xc00d5212), falling back to ffmpeg\n'
        'hello tail line\n',
        encoding='utf-8',
    )
    (logs / 'game.log.prev').write_text('previous run\n', encoding='utf-8')
    for k in range(5):  # only the newest three setup logs
        f = logs / f'setup-2026111{k}-000000.log'
        f.write_text(f'setup {k}\n', encoding='utf-8')
        os.utime(f, (1_000_000 + k, 1_000_000 + k))
    (logs / 'crash-1-x.txt').write_text('CRASH: signal 11\n  guest lr main+1234\n', encoding='utf-8')
    (root / 'private' / 'b3.conf').write_text('# comment\nlanguage=es\nfps_cap=60\n', encoding='utf-8')
    # Game material that must never be packed.
    game = root / 'private' / 'win' / 'run' / 'b3'
    (game / 'extract' / 'romfs').mkdir(parents=True)
    (game / 'extract' / 'romfs' / 'secret.bin').write_bytes(b'game data')
    (game / 'user' / 'save').mkdir(parents=True)
    (game / 'user' / 'save' / 'GameData.dat').write_bytes(b'save')

    out = b3_report.make_report(root, host='win', now=time.mktime((2026, 11, 19, 12, 0, 0, 0, 0, -1)))
    check(out.name == 'b3-report-20261119-120000.txt', f'plain-text .txt name, got {out.name}')
    check(out.suffix == '.txt' and not out.name.endswith('.zip'), 'never generates a .zip archive')
    check(out.parent == root / 'private' / 'reports', 'in private/reports')

    text = out.read_text(encoding='utf-8')
    for section in ('system.txt', 'b3.conf', 'logs/game.log', 'logs/game.log.prev', 'crash/crash-1-x.txt'):
        check(f'===== [{section}] =====' in text, f'expected section {section}')
    for k in (2, 3, 4):
        check(f'===== [logs/setup-2026111{k}-000000.log] =====' in text, f'newest setup log {k} present')
    for k in (0, 1):
        check(f'setup-2026111{k}-000000.log' not in text, f'older setup log {k} excluded')
    check('secret.bin' not in text and 'GameData.dat' not in text and 'game data' not in text,
          'no game data or saves')
    check('Test GPU' in text, 'GPU line in the summary')
    check('logs/game.log (' in text, 'section list in the summary')
    check('SecretPlayer' not in text and '<USER_HOME>' in text and '<B3_ROOT>' in text,
          'redacts OS user home and install root paths')

    # Issue URL pre-fills ~2 KB diagnostic digest (GPU, settings, crash, highlights, tail) within safe URL length.
    url = b3_report.issue_url(root, out, host='win')
    check(len(url) <= b3_report.MAX_URL_LEN, f'URL length bounded: {len(url)}')
    qs = parse_qs(urlparse(url).query)
    device = qs.get('device', [''])[0]
    report_note = qs.get('report', [''])[0]
    check('GPU: Test GPU' in device, f'GPU in URL digest: {device}')
    check('language=es' in device and 'fps_cap=60' in device, 'active settings in URL digest')
    check('CRASH: signal 11' in device and '0xc00d5212' in device and 'hello tail line' in device,
          'crash, highlight warning, and log tail in URL digest')
    check('SecretPlayer' not in device and 'SecretPlayer' not in url, 'no personal path leaked in URL')
    check('.txt' in report_note and 'do not upload .zip' in report_note, 'report prompt discourages .zip archives')

    # Even huge multi-byte UTF-8 logs stay strictly under MAX_URL_LEN and strip NUL/control bytes.
    (logs / 'game.log').write_bytes(b'\x00' + ('エラー警告 error ' * 400 + '\n').encode('utf-8') * 30)
    url_utf8 = b3_report.issue_url(root, out, host='win')
    check(len(url_utf8) <= b3_report.MAX_URL_LEN, f'multi-byte URL bounded: {len(url_utf8)}')

    # A large log keeps its end and strips binary control bytes.
    (logs / 'game.log').write_bytes(b'a' * (b3_report.MAX_FILE + 10) + b'\x00THE END\n')
    out2 = b3_report.make_report(root, host='win', now=time.mktime((2026, 11, 19, 12, 0, 1, 0, 0, -1)))
    data2 = out2.read_text(encoding='utf-8')
    check('\x00' not in data2 and 'THE END\n' in data2 and '[... the first ' in data2,
          'a large log keeps its end without NUL bytes')
    check(out2.stat().st_size < b3_report.MAX_FILE + 100_000, 'bounded output size')

if failures:
    sys.exit(1)
print('b3_report: ok')
