import socket
import sys
import unittest
from pathlib import Path
from unittest.mock import Mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]/'host'))
from qemu_serial import SerialGuest


class SerialTransportTests(unittest.TestCase):
    def link(self, chunks):
        link = SerialGuest.__new__(SerialGuest)
        link.buffer, link.closed = bytearray(), False
        link.connection = Mock()
        link.connection.recv.side_effect = chunks
        return link

    def test_partial_line_survives_timeout_and_coalesced_next_line(self):
        link = self.link([b'{"seq":', socket.timeout(), b'1}\n{"seq":2}\n', b''])
        self.assertEqual(link.readline(100), b'{"seq":1}\n')
        self.assertEqual(link.readline(100), b'{"seq":2}\n')
        self.assertEqual(link.readline(100), b'')

    def test_limit_and_eof_preserve_bytes_without_inventing_a_newline(self):
        link = self.link([b'abcdef\ntruncated', b''])
        self.assertEqual(link.readline(4), b'abcd')
        self.assertEqual(link.readline(4), b'ef\n')
        self.assertEqual(link.readline(100), b'truncated')

    def test_send_uses_complete_command_and_rejects_frame_injection(self):
        link = self.link([])
        link.send('lease 3000 holder=ai-live mode=solver')
        link.connection.sendall.assert_called_once_with(b'lease 3000 holder=ai-live mode=solver\n')
        for line in ('a\nb', 'a\rb', 'a\x00b', 'a'*1023):
            with self.assertRaises(ValueError):
                link.send(line)
        self.assertEqual(link.connection.sendall.call_count, 1)


if __name__ == '__main__':
    unittest.main()
