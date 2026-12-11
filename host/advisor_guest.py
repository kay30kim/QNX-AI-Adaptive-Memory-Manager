"""Boot manifest shared by single- and multi-application advisor runs."""
from pathlib import Path
import qnx_ifs
from qnx_ifs import ROOT
from qemu_serial import SerialGuest

# Dedicated QEMU UART, not an interactive terminal. QNX's 8250 driver leaves
# the hardware FIFOs disabled unless -t/-T are supplied. Enable receive FIFO
# at the first byte and batch transmit interrupts, instead of overflowing a
# one-byte receiver / interrupting the guest for every telemetry byte.
# See QNX SDP 8.0 Utilities Reference: devc-ser8250 and devc-* options.
# COM1 belongs to the boot/kernel debug callout. Use COM2 exclusively for
# control; its first driver instance is still named /dev/ser1.
# Allow a bounded burst of control frames while command replies wait for output.
# The default 2 KiB driver input queue can truncate such a burst mid-command.
SERIAL_DRIVER = 'devc-ser8250 -E -S -F -b 115200 -I 8192 -t 1 -T 14 -u 1 2f8,3'


def build_guest(out, seconds, commands=None, extra_files=None):
    commands = commands if commands is not None else ['#!/bin/sh', SERIAL_DRIVER, 'waitfor /dev/ser1 10',
                '/proc/boot/memgov_policy_test > /dev/shmem/policy-test.log 2>&1',
                'echo POLICY_EXIT=$? > /dev/shmem/policy-exit.log',
                '/proc/boot/memgov -c /proc/boot/memgov-live.conf -s /dev/shmem/state > /dev/shmem/memgov.log 2>&1 &',
                'sleep 2',
                '/proc/boot/memgovctl stream 1000 --commands --serial-raw < /dev/ser1 > /dev/ser1 2>&1 &',
                'sleep 1',
                f'/proc/boot/memory_workload --mode cache --memgov --live-cache --bytes 65536 --pool-blocks 128 --cache-bytes 8388608 --keys 128 --requests {seconds*50+1500} --interval-ms 20 > /dev/shmem/workload.log 2>&1',
                'echo WORKLOAD_EXIT=$? >> /dev/shmem/workload.log', 'sleep 20']
    (out/'live.sh').write_text('\n'.join(commands)+'\n',encoding='ascii',newline='\n')
    files = {name:ROOT/'.build/qnx'/name for name in ('memgov','memgovctl','memory_workload','memgov_policy_test')}
    files.update({'live.sh':out/'live.sh','memgov-live.conf':ROOT/'config/memgov-live.conf'})
    files.update(extra_files or {})
    qnx_ifs.build(out, 'live', files, entry='live.sh')

