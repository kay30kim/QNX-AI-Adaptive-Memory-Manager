"""Shared IFS builder and QEMU arguments for isolated QNX development guests.

Workloads supply their boot script and file manifest; the template is never edited.
This module performs no work when imported and never passes API keys to build/QEMU.
"""
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
VM = ROOT.parent / 'qnx-hello-vm'


def without_key():
    return {k: v for k, v in os.environ.items() if k.upper() != 'OPENAI_API_KEY'}


def sdk_environment():
    config = ROOT / 'qnx.local.json'
    saved = json.loads(config.read_text(encoding='utf-8-sig')) if config.is_file() else {}
    path = Path(os.environ.get('QNX_SDP_ENV') or saved.get('SdkEnv') or Path.home() / 'qnx800/qnxsdp-env.bat')
    if not path.is_file():
        raise ValueError('QNX SDP environment is missing; set QNX_SDP_ENV or SdkEnv in qnx.local.json')
    return path


def template():
    text = (VM / 'output/build/ifs.build').read_text(encoding='utf-8')
    if text.count('/proc/boot/hello\n') != 1:
        raise ValueError('Expected exactly one hello startup entry in IFS template')
    return text


def image_text(base, files, *, entry=None, interactive=False):
    if entry is not None:
        base = base.replace('/proc/boot/hello\n', '/proc/boot/sh /proc/boot/' + entry + '\n', 1)
    if not interactive:
        base = base.replace('    /proc/boot/startup.sh',
                            '    waitfor /dev/shmem/never-start-another-service 3600')
    for name, value in files.items():
        if '/' in name or '\\' in name or any(c.isspace() for c in name):
            raise ValueError('Invalid guest file name')
        path, mode = value if isinstance(value, tuple) else (value, '0755')
        path = Path(path)
        if not path.is_file():
            raise FileNotFoundError(path)
        if any(c in str(path) for c in '\r\n'):
            raise ValueError('Invalid host path')
        base += f'\n[uid=0 gid=0 perms={mode}] /proc/boot/{name}={path.as_posix()}\n'
    return base


def build(out, name, files, *, entry=None, base=None, sdk=None, interactive=False):
    out = Path(out).resolve()
    sdk = Path(sdk) if sdk else sdk_environment()
    text = image_text(template() if base is None else base, files, entry=entry, interactive=interactive)
    (out / f'{name}.build').write_text(text, encoding='ascii', newline='\n')
    target = sdk.parent / 'target/qnx'
    batch = (f'@echo off\ncall "{sdk}" >nul\n@echo off\nif errorlevel 1 exit /b 1\n'
             f'cd /d "{VM}"\nset "MKFS_PATH={target}/x86_64;{target}/x86_64/boot/sys;{target};."\n'
             f'set "PROCESSOR=x86_64"\nmkifs -o "{out}" "{out / (name + ".build")}" "{out / (name + ".bin")}"\nexit /b %errorlevel%\n')
    (out / 'build.cmd').write_text(batch, encoding='ascii')
    subprocess.run(['cmd', '/d', '/c', str(out / 'build.cmd')], check=True, env=without_key())
    return out / f'{name}.bin'


def qemu_arguments(qemu, image, *, ram=512, serial='stdio', cpus=2):
    return [str(qemu), '-cpu', 'max', '-m', str(ram), '-smp', str(cpus),
            '-display', 'none', '-serial', serial, '-monitor', 'none',
            '-nic', 'none', '-kernel', str(image)]
