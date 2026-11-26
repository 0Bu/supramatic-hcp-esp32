"""POSIX read-only TTY access without any DTR/RTS or serial write operation."""
import fcntl
import os
import select
import termios


class ReadOnlyTty:
    def __init__(self, path):
        self.path = path
        self.fd = None

    def open(self):
        descriptor = os.open(self.path, os.O_RDONLY | os.O_NOCTTY | os.O_NONBLOCK)
        try:
            fcntl.ioctl(descriptor, termios.TIOCEXCL)
            attributes = termios.tcgetattr(descriptor)
            attributes[0] = 0
            attributes[1] = 0
            attributes[2] &= ~(termios.CSIZE | termios.PARENB | termios.CSTOPB | termios.HUPCL)
            attributes[2] |= termios.CS8 | termios.CLOCAL | termios.CREAD
            if hasattr(termios, 'CRTSCTS'):
                attributes[2] &= ~termios.CRTSCTS
            attributes[3] = 0
            attributes[4] = attributes[5] = termios.B115200
            attributes[6][termios.VMIN] = 0
            attributes[6][termios.VTIME] = 0
            termios.tcsetattr(descriptor, termios.TCSANOW, attributes)
            self.fd = descriptor
        except BaseException:
            os.close(descriptor)
            raise

    def read(self, size):
        ready, _, _ = select.select([self.fd], [], [], .2)
        if not ready:
            return b''
        data = os.read(self.fd, size)
        if not data:
            raise OSError('USB TTY disconnected (EOF)')
        return data

    def close(self):
        if self.fd is not None:
            os.close(self.fd)
            self.fd = None
