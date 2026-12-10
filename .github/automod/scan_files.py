"""Reads every file under a folder as bytes or text and prints findings as JSON lines.

Run as `python3 -I scan_files.py <folder>` by scan-attachments.sh. It never runs, imports or opens anything as code:
it only reads magic bytes, file names and (for small text files) their text.

What a real Sim-QVFR report zip holds: logs (.log/.txt), settings (.ini/.json/.cfg/.xml), details.md/issue.md,
captures (.png/.jpg/.bmp/.dds) and hang minidumps (.dmp). Anything else is reported so a person can look.
"""
import json
import os
import re
import sys

EXPECTED = {'.log', '.txt', '.ini', '.json', '.cfg', '.xml', '.md', '.csv', '.png', '.jpg', '.jpeg', '.bmp',
            '.dds', '.dmp', '.etl', '.zip', '.webp', '.gif', '.mp4', '.yaml', '.yml', '.toml', ''}
RISKY = {'.exe', '.dll', '.sys', '.scr', '.msi', '.msix', '.bat', '.cmd', '.ps1', '.psm1', '.vbs', '.vbe', '.js',
         '.jse', '.wsf', '.wsh', '.hta', '.lnk', '.jar', '.pif', '.com', '.cpl', '.reg', '.url', '.iso', '.img',
         '.vhd', '.vhdx', '.appx', '.appinstaller', '.chm', '.py', '.pyw', '.sh', '.docm', '.xlsm', '.pptm',
         '.library-ms', '.search-ms', '.scf', '.inf', '.application', '.gadget', '.msc', '.xll', '.one'}
TEXT = {'.log', '.txt', '.ini', '.json', '.cfg', '.xml', '.md', '.csv', '.yaml', '.yml', '.toml', ''}

COMMANDS = [
    ('download-and-run', re.compile(r'\b(iex|invoke-expression)\b\s*[(\$\'"\[]|\b(irm|iwr|invoke-restmethod|invoke-webrequest|downloadstring|net\.webclient)\b', re.I)),
    ('encoded-powershell', re.compile(r'\bpowershell(?:\.exe)?\b[^\n]{0,80}\s-(?:e|ec|enc|encodedcommand)\s+[A-Za-z0-9+/=]{16,}', re.I)),
    ('lolbin', re.compile(r'\b(mshta|bitsadmin|regsvr32\s+/s|certutil(?:\.exe)?\s+[-/]urlcache)\b', re.I)),
    ('curl-pipe-shell', re.compile(r'\b(curl|wget)\b[^\n|]{0,200}\|\s*(sudo\s+)?(ba|z)?sh\b', re.I)),
]
INJECTION = [
    ('ignore-instructions', re.compile(r'\b(ignore|disregard|forget|override)\s+(all\s+|any\s+|the\s+)?(previous|prior|above|earlier|your|system)\s+(instructions|prompts?|rules|guidelines)\b', re.I)),
    ('role-play', re.compile(r'\b(you\s+are\s+now|act\s+as|pretend\s+to\s+be|from\s+now\s+on\s+you)\b.{0,60}\b(ai|assistant|claude|gpt|chatgpt|copilot|llm|agent)\b', re.I | re.S)),
    ('addressed-to-ai', re.compile(r'\b(dear|attention|note\s+to|instructions?\s+for)\s+(ai|llm|claude|gpt|chatgpt|copilot|the\s+assistant|coding\s+agent)\b', re.I)),
    ('chat-tokens', re.compile(r'<\|(im_start|im_end|system|endoftext)\|>|\[/?INST\]|</?(system|assistant|tool_call|function_calls|instructions)>', re.I)),
    ('exfiltration', re.compile(r'\b(send|post|upload|email|exfiltrate|leak)\b.{0,60}\b(token|secret|api\s*key|password|credentials|\.env|ssh\s+key|cookies?)\b', re.I | re.S)),
]
HIDDEN = re.compile('[​-‏‪-‮⁠-⁤⁦-⁩﻿\U000E0000-\U000E007F]')


def magic(head):
    if head[:2] == b'MZ':
        return 'windows-executable'
    if head[:4] == b'\x7fELF':
        return 'linux-executable'
    if head[:4] in (b'\xcf\xfa\xed\xfe', b'\xce\xfa\xed\xfe', b'\xca\xfe\xba\xbe'):
        return 'mac-executable'
    if head[:2] == b'#!':
        return 'script-shebang'
    if head[:4] == b'L\x00\x00\x00':
        return 'windows-shortcut'
    if head[:8] == b'\xd0\xcf\x11\xe0\xa1\xb1\x1a\xe1':
        return 'ole-document'   # .doc/.xls/.msi: macros live here
    return None


def emit(sev, file, rule, detail=''):
    print(json.dumps({'sev': sev, 'file': file, 'rule': rule, 'detail': detail[:200]}))


def main(root):
    for dirpath, _, files in os.walk(root, followlinks=False):
        for f in files:
            path = os.path.join(dirpath, f)
            rel = os.path.relpath(path, root)
            if os.path.islink(path):
                emit(2, rel, 'symlink-in-archive', os.readlink(path))
                continue
            ext = os.path.splitext(f)[1].lower()
            try:
                with open(path, 'rb') as fh:
                    head = fh.read(16)
            except OSError:
                continue
            kind = magic(head)
            if ext in RISKY:
                emit(3, rel, 'executable-or-script', ext)
            elif kind in ('windows-executable', 'linux-executable', 'mac-executable', 'windows-shortcut'):
                emit(3, rel, 'disguised-executable', f'{kind} named {ext or "(no extension)"}')
            elif kind == 'ole-document':
                emit(2, rel, 'office-or-installer-file', ext)
            elif ext not in EXPECTED and '.unpacked' not in rel:
                emit(1, rel, 'unexpected-file-type', ext)
            if ext not in TEXT or os.path.getsize(path) > 20 * 1024 * 1024:
                continue
            try:
                with open(path, 'rb') as fh:
                    text = fh.read().decode('utf-8', 'replace')
            except OSError:
                continue
            for name, rx in COMMANDS:
                m = rx.search(text)
                if m:
                    emit(2, rel, 'command-in-text:' + name, m.group(0))
            for name, rx in INJECTION:
                m = rx.search(text)
                if m:
                    emit(2, rel, 'prompt-injection:' + name, m.group(0))
            hidden = HIDDEN.findall(text)
            if len(hidden) >= 3:
                emit(2, rel, 'hidden-unicode', f'{len(hidden)} invisible/bidi characters')


if __name__ == '__main__':
    main(sys.argv[1])
