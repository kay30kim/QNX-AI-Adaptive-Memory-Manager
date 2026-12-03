"""Private loopback transport for QEMU's backpressure-aware socket chardev.

Windows QEMU stdio drops a pending byte when the UART cannot accept it. A
socket chardev instead leaves unread bytes queued until the UART is ready.
The guest still uses its serial driver; no guest network stack is enabled.
"""
import socket
import subprocess


class SerialGuest:
    def __init__(self, qemu, out, env):
        self.proc = self.connection = None
        self.buffer = bytearray()
        self.closed = False
        self.log = (out/'qemu.log').open('wb')
        try:
            with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as listener:
                listener.bind(('127.0.0.1', 0))
                listener.listen(1)
                listener.settimeout(10)
                port = listener.getsockname()[1]
                # The parent owns the port before launch: no reserve/rebind race.
                self.proc = subprocess.Popen([
                    str(qemu), '-cpu', 'max', '-m', '512', '-smp', '2', '-display', 'none',
                    '-serial', 'file:'+str(out/'boot.log'),
                    '-chardev', f'socket,id=control,host=127.0.0.1,port={port},server=off,nodelay=on',
                    '-serial', 'chardev:control', '-monitor', 'none', '-nic', 'none',
                    '-kernel', str(out/'live.bin')],
                    stdin=subprocess.DEVNULL, stdout=self.log, stderr=subprocess.STDOUT, env=env)
                self.connection, _ = listener.accept()
                self.connection.settimeout(1)
                self.connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        except BaseException:
            self.close()
            raise

    def send(self, line):
        if '\n' in line or '\r' in line or '\x00' in line:
            raise ValueError('One complete command per send is required')
        data = (line+'\n').encode('ascii')
        if len(data) >= 1024:
            raise ValueError('Command exceeds the target line buffer')
        self.connection.sendall(data)

    def readline(self, limit):
        # Do not use socket.makefile with timeouts: a timeout can strand its
        # buffered partial line. Preserve framing explicitly across recv calls.
        while True:
            newline = self.buffer.find(b'\n')
            size = min(newline+1, limit) if newline >= 0 else limit
            if len(self.buffer) >= size:
                line = bytes(self.buffer[:size])
                del self.buffer[:size]
                return line
            if self.closed:
                return b''
            try:
                data = self.connection.recv(65536)
            except socket.timeout:
                continue
            except OSError:
                data = b''
            if not data:
                line = bytes(self.buffer)
                self.buffer.clear()
                return line
            self.buffer.extend(data)

    def close(self):
        self.closed = True
        if self.proc is not None and self.proc.poll() is None:
            self.proc.terminate()
            self.proc.wait(timeout=10)
        if self.connection is not None:
            try:
                self.connection.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            self.connection.close()
        self.log.close()
