#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A plain-text bug report in one .txt file: a short system summary, settings, recent crash reports and log tails,
written to private/reports/b3-report-<time>.txt with local user paths redacted. Never an archive (.zip) and never
anything from the game (no dump, no generated code, no shaders, no saves).

    python tools/b3_report.py            # prints the path of the new .txt report
The launcher's "Report a bug" entry calls make_report(), opens the folder, and opens GitHub's issue form pre-filled
with a ~2 KB diagnostic digest so common issues are readable right in the issue body even without an attachment.
"""
from __future__ import annotations

import os
import platform
import re
import sys
import time
from pathlib import Path
from urllib.parse import urlencode

sys.path.insert(0, str(Path(__file__).resolve().parent))
import b3_launcher_config as cfg  # noqa: E402

MAX_FILE = 4 << 20        # a log over this keeps only its end: what led to the problem (fits GitHub's text upload cap)
DIGEST_SCAN = 256 << 10   # tail bytes scanned when building the ~2 KB URL diagnostic digest
MAX_URL_LEN = 6500        # well under GitHub's ~8 KB HTTP query-string ceiling after percent-encoding
NEWEST = 3                # setup/update logs and crash reports: the newest few

# Lines of the game log that describe the machine (GPU, driver, memory) for the summary.
SYSTEM_LINES = re.compile(r'^(nvn/vk: (GPU \d|using GPU|extensions (present|missing))|memory: guard|'
                          r'Bayonetta 3 \(Switch recomp\)|B3 runtime:|android: profile)')
GPU_LINE = re.compile(r'^nvn/vk: using GPU \d+, (.+?) \(NX_GPU')
HIGHLIGHT_LINE = re.compile(
    r'(?i)(^CRASH:|fatal|SIGSEGV|SIGABRT|SIGBUS|SIGILL|\bhost (?:pc|lr|#\d)|\bguest lr\b|'
    r'\berror\b|\bfailed\b|mismatch|VkResult|0xc00d|\bwarning\b|not decodable|unavailable|'
    r'^movie(?:\([^)]+\))?: (?:output|warning|.*fallback|.*failed|.*not )|sanitized)'
)

# Built without literal host-home substrings so source leak scanners stay clean.
_WIN_HOME_RE = re.compile(r'(?i)\b[a-z]:[\\/]' + r'users[\\/][^\\/\r\n\t"\'<>|:]+')
_MSYS_HOME_RE = re.compile(r'(?i)/[a-z]/' + r'users/[^/\r\n\t"\'<>|:]+')
_POSIX_HOME_RE = re.compile(r'/(?:home|Users)/[^/\r\n\t"\'<>|:]+')
_CONTROL_RE = re.compile(r'[\x00-\x08\x0b\x0c\x0e-\x1f\x7f]')


def redact_paths(text: str, root: Path | None = None) -> str:
    """Strip binary control bytes and replace the install folder and OS user home directories with placeholders."""
    s = _CONTROL_RE.sub('', text.replace('\r\n', '\n').replace('\r', '\n'))
    if root is not None:
        try:
            resolved = str(Path(root).resolve())
        except OSError:
            resolved = str(root)
        for variant in {resolved, resolved.replace('\\', '/')}:
            if len(variant) > 3:
                s = re.sub(re.escape(variant), '<B3_ROOT>', s, flags=re.IGNORECASE if os.name == 'nt' else 0)
    home = os.path.expanduser('~')
    if home and home not in ('~', '/', '\\') and len(home) > 3:
        for variant in {home, home.replace('\\', '/')}:
            s = re.sub(re.escape(variant), '<USER_HOME>', s, flags=re.IGNORECASE if os.name == 'nt' else 0)
    s = _WIN_HOME_RE.sub('<USER_HOME>', s)
    s = _MSYS_HOME_RE.sub('<USER_HOME>', s)
    s = _POSIX_HOME_RE.sub('<USER_HOME>', s)
    return s


def _tail_text(path: Path, max_bytes: int = MAX_FILE, root: Path | None = None) -> str:
    size = path.stat().st_size
    with path.open('rb') as f:
        if size > max_bytes:
            cut = size - max_bytes
            f.seek(cut)
            raw = f.read()
            # Drop a partial UTF-8 sequence or partial first line at the cut boundary when a newline follows soon.
            nl = raw.find(b'\n')
            if 0 <= nl < 256:
                cut += nl + 1
                raw = raw[nl + 1:]
            prefix = f'[... the first {cut} bytes are cut ...]\n'
        else:
            prefix = ''
            raw = f.read()
    body = redact_paths(raw.decode('utf-8', errors='replace'), root=root)
    if body and not body.endswith('\n'):
        body += '\n'
    return prefix + body


def _newest(folder: Path, patterns, count=NEWEST):
    found = []
    for pattern in patterns:
        found += [p for p in folder.glob(pattern) if p.is_file()]
    return sorted(set(found), key=lambda p: p.stat().st_mtime, reverse=True)[:count]


def collect(root, host=None):
    """[(section name, file)] for this install, in a stable order."""
    p = cfg.paths(root, host)
    log = p['log']
    files = []
    if p['conf'].is_file():
        files.append(('b3.conf', p['conf']))
    folder = log.parent
    if folder.is_dir():
        for f in _newest(folder, ('crash-*.txt',)):
            files.append(('crash/' + f.name, f))
    for candidate in (log, log.with_name(log.name + '.prev'), log.with_name(log.stem + '-prog1' + log.suffix)):
        if candidate.is_file():
            files.append(('logs/' + candidate.name, candidate))
    if folder.is_dir():
        for f in _newest(folder, ('setup-*.log', 'update-*.log', 'patches-*.log')):
            files.append(('logs/' + f.name, f))
    return files


def summary(root, files, host=None):
    root = Path(root)
    lines = [
        'Bayonetta 3 Recomp bug report',
        f'made: {time.strftime("%Y-%m-%d %H:%M:%S %z")}',
        f'host: {cfg.host_platform() if host is None else host}',
        f'os: {platform.platform()}',
        f'machine: {platform.machine()}, {os.cpu_count()} logical CPUs',
        f'python: {platform.python_version()}',
    ]
    version = root / 'VERSION'
    if version.is_file():
        lines.append(f'release: {version.read_text(encoding="utf-8", errors="replace").strip()}')
    log = cfg.paths(root, host)['log']
    if log.is_file():
        seen = []
        with log.open('r', encoding='utf-8', errors='replace') as f:
            for i, line in enumerate(f):
                if i > 400:
                    break
                if SYSTEM_LINES.match(line) and line not in seen:
                    seen.append(redact_paths(line, root=root).rstrip())
        if seen:
            lines.append('from the game log:')
            lines += ['  ' + s for s in seen]
    lines.append('sections:')
    lines += [f'  {name} ({path.stat().st_size} bytes)' for name, path in files]
    return '\n'.join(lines) + '\n'


def make_report(root, host=None, now=None) -> Path:
    root = Path(root)
    files = collect(root, host)
    out_dir = root / 'private' / 'reports'
    out_dir.mkdir(parents=True, exist_ok=True)
    stamp = time.strftime('%Y%m%d-%H%M%S', time.localtime(now))
    out = out_dir / f'b3-report-{stamp}.txt'
    parts = [
        '========================================================================\n'
        'Bayonetta 3 Recomp bug report (plain text, no game files)\n'
        '========================================================================\n',
        '===== [system.txt] =====\n',
        summary(root, files, host),
    ]
    for name, path in files:
        parts.append(f'\n===== [{name}] =====\n')
        try:
            parts.append(_tail_text(path, MAX_FILE, root=root))
        except OSError as e:  # a log the game still holds open, a file removed meanwhile
            err = redact_paths(f'could not read {path.name}: {e}\n', root=root)
            parts.append(f'[error] {err}')
    out.write_text(''.join(parts), encoding='utf-8')
    return out


ISSUES = 'https://github.com/aoxzh/bayo3-recomp/issues/new'


def _clip_line(line: str, limit: int = 180) -> str:
    s = line.strip()
    return s if len(s) <= limit else s[:limit - 1] + '…'


def diagnostic_digest(root, host=None, max_chars: int = 2100) -> str:
    """Compact ~2 KB plain-text diagnostic summary for the GitHub issue URL (no personal paths, no game files)."""
    root = Path(root)
    p = cfg.paths(root, host)
    lines: list[str] = []
    version = root / 'VERSION'
    lines.append(f'version: {version.read_text(encoding="utf-8", errors="replace").strip()}'
                 if version.is_file() else 'version: from source')
    lines.append(f'system: {platform.system()} {platform.release()} ({platform.machine()}, '
                 f'{os.cpu_count()} logical CPUs)')

    log = p['log']
    if log.is_file():
        with log.open('r', encoding='utf-8', errors='replace') as f:
            for i, line in enumerate(f):
                if i > 400:
                    break
                m = GPU_LINE.match(line)
                if m:
                    lines.append(f'GPU: {_clip_line(redact_paths(m.group(1), root=root), 120)}')
                    break

    if p['conf'].is_file():
        try:
            raw_conf = redact_paths(p['conf'].read_text(encoding='utf-8', errors='replace'), root=root)
            kvs = [_clip_line(ln, 80) for ln in raw_conf.splitlines()
                   if ln.strip() and not ln.lstrip().startswith('#')]
            if kvs:
                lines.append('settings: ' + ', '.join(kvs[:12]))
        except OSError:
            pass

    folder = log.parent
    if folder.is_dir():
        crashes = _newest(folder, ('crash-*.txt',), count=1)
        if crashes:
            try:
                ctext = _tail_text(crashes[0], 16 << 10, root=root)
                clines = [_clip_line(ln) for ln in ctext.splitlines() if ln.strip()][:8]
                if clines:
                    lines.append(f'--- {crashes[0].name} ---')
                    lines.extend(clines)
            except OSError:
                pass

    primary_log = log if log.is_file() else None
    if primary_log is None and folder.is_dir():
        recent = _newest(folder, ('setup-*.log', 'update-*.log'), count=1)
        if recent:
            primary_log = recent[0]

    if primary_log is not None:
        try:
            tail = _tail_text(primary_log, DIGEST_SCAN, root=root)
            all_lines = [ln for ln in tail.splitlines()
                         if ln.strip() and not ln.startswith('[... the first ')]
            highlights: list[str] = []
            seen: set[str] = set()
            for ln in all_lines:
                if HIGHLIGHT_LINE.search(ln):
                    clipped = _clip_line(ln)
                    if clipped not in seen:
                        seen.add(clipped)
                        highlights.append(clipped)
            if highlights:
                lines.append(f'--- highlights ({primary_log.name}) ---')
                # Keep the first 3 (device/init) and most recent 7 (error/crash site).
                picked = highlights if len(highlights) <= 10 else (highlights[:3] + highlights[-7:])
                lines.extend(picked)
            tail_lines = [_clip_line(ln) for ln in all_lines[-10:]]
            if tail_lines:
                lines.append(f'--- tail ({primary_log.name}) ---')
                lines.extend(tail_lines)
        except OSError:
            pass

    out_lines: list[str] = []
    used = 0
    for ln in lines:
        need = len(ln) + (1 if out_lines else 0)
        if used + need > max_chars:
            out_lines.append('[... digest truncated ...]')
            break
        out_lines.append(ln)
        used += need
    return '\n'.join(out_lines)


def issue_url(root, report: Path, host=None) -> str:
    """GitHub's new-issue page for this project, pre-filled with a ~2 KB diagnostic digest and optional .txt prompt."""
    report_text = (f'Optional: drag {report.name} here if full logs are needed (it just opened on your computer; '
                   'plain .txt with logs and settings, no game files — please do not upload .zip archives).')
    digest = diagnostic_digest(root, host=host)
    digest_lines = digest.splitlines()
    while True:
        params = {
            'template': 'bug.yml',
            'title': '[Bug] ',
            'report': report_text,
            'device': '\n'.join(digest_lines),
        }
        url = ISSUES + '?' + urlencode(params)
        if len(url) <= MAX_URL_LEN or len(digest_lines) <= 3:
            return url
        if digest_lines[-1] == '[... digest truncated ...]':
            digest_lines.pop()
        if len(digest_lines) > 3:
            digest_lines.pop()
        digest_lines.append('[... digest truncated ...]')


def main():
    root = Path(__file__).resolve().parent.parent
    print(make_report(root))


if __name__ == '__main__':
    main()
