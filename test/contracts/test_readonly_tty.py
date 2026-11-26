"""Verify USB observation never issues serial writes or modem-line controls."""
import importlib.util
from pathlib import Path
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('readonly_tty', ROOT / 'scripts/readonly-tty.py')
tty = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tty)


class ReadOnlyTtyTests(unittest.TestCase):
    def attributes(self):
        c = tty.termios
        return [255, 255, c.HUPCL | c.PARENB | c.CSTOPB | c.CS7, 255, 0, 0, [0] * 64]

    def test_open_uses_read_only_and_only_exclusive_ioctl(self):
        attributes = self.attributes()
        with patch.object(tty.os, 'open', return_value=31) as opened, \
             patch.object(tty.fcntl, 'ioctl') as ioctl, \
             patch.object(tty.termios, 'tcgetattr', return_value=attributes), \
             patch.object(tty.termios, 'tcsetattr') as configured:
            port = tty.ReadOnlyTty('/dev/test')
            port.open()
            flags = opened.call_args.args[1]
            self.assertEqual(flags & tty.os.O_ACCMODE, tty.os.O_RDONLY)
            self.assertTrue(flags & tty.os.O_NOCTTY)
            self.assertTrue(flags & tty.os.O_NONBLOCK)
            ioctl.assert_called_once_with(31, tty.termios.TIOCEXCL)
            configured.assert_called_once_with(31, tty.termios.TCSANOW, attributes)
            self.assertFalse(attributes[2] & tty.termios.HUPCL)
            self.assertEqual(port.fd, 31)

    def test_setup_failure_closes_descriptor(self):
        with patch.object(tty.os, 'open', return_value=32), \
             patch.object(tty.fcntl, 'ioctl', side_effect=OSError('busy')), \
             patch.object(tty.os, 'close') as closed:
            port = tty.ReadOnlyTty('/dev/test')
            with self.assertRaises(OSError):
                port.open()
            closed.assert_called_once_with(32)
            self.assertIsNone(port.fd)

    def test_read_timeout_never_writes(self):
        port = tty.ReadOnlyTty('/dev/test')
        port.fd = 33
        with patch.object(tty.select, 'select', return_value=([], [], [])), \
             patch.object(tty.os, 'read') as read, patch.object(tty.os, 'write') as write:
            self.assertEqual(port.read(256), b'')
            read.assert_not_called()
            write.assert_not_called()

    def test_read_data_and_disconnect(self):
        port = tty.ReadOnlyTty('/dev/test')
        port.fd = 34
        with patch.object(tty.select, 'select', return_value=([34], [], [])), \
             patch.object(tty.os, 'read', side_effect=[b'raw', b'']):
            self.assertEqual(port.read(3), b'raw')
            with self.assertRaises(OSError):
                port.read(3)

    def test_close_does_not_change_modem_lines(self):
        port = tty.ReadOnlyTty('/dev/test')
        port.fd = 35
        with patch.object(tty.os, 'close') as closed, patch.object(tty.fcntl, 'ioctl') as ioctl:
            port.close()
            port.close()
            closed.assert_called_once_with(35)
            ioctl.assert_not_called()
            self.assertIsNone(port.fd)
