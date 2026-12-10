#!/usr/bin/env python3
# SPDX-License-Identifier: APSL-2.0
"""Write the smallest static x86_64 Mach-O XNU execs as /sbin/launchd in the x86world test disk.

The guest has no Darwin userland: this init only proves the hosted machine layer's Ring 3 path. It opens /dev/console
(devfs, which XNU mounts once the root has a /dev directory), writes one line through write(2) (XNU's unix_syscall64 and
the hosted copyin), and exits with 0. No dyld, no libSystem: XNU loads a static MH_EXECUTE from LC_UNIXTHREAD and gives
it its own stack.

    python3 mini-init.py OUT
"""
import struct
import sys

BASE = 0x100000000                     # where the image's __TEXT is linked
PAGE = 0x1000
MH_EXECUTE = 2
CPU_TYPE_X86_64 = 0x01000007
MH_NOUNDEFS = 0x1
LC_SEGMENT_64 = 0x19
LC_UNIXTHREAD = 0x5
LC_VERSION_MIN_MACOSX = 0x24
X86_THREAD_STATE64 = 4
VM_PROT_READ, VM_PROT_WRITE, VM_PROT_EXECUTE = 1, 2, 4
SYS_OPEN = 0x2000005
SYS_WRITE = 0x2000004
SYS_EXIT = 0x2000001

PATH = b"/dev/console\0"
MESSAGE = b"linux64: ring 3 ran /sbin/launchd and made a system call\n"


class Code:
    """Just enough x86-64 to emit this init: mov imm32, lea rip-relative, syscall, and fixups by label."""

    def __init__(self):
        self.buf = bytearray()
        self.labels = {}
        self.fixups = []               # (position of the disp32, label, end of the instruction)

    def mov_eax(self, imm):
        self.buf += bytes([0xb8]) + struct.pack("<I", imm)

    def mov_edi(self, imm):
        self.buf += bytes([0xbf]) + struct.pack("<I", imm)

    def mov_esi(self, imm):
        self.buf += bytes([0xbe]) + struct.pack("<I", imm)

    def mov_to_edi_from_eax(self):
        self.buf += bytes([0x89, 0xc7])

    def xor_edi(self):
        self.buf += bytes([0x31, 0xff])

    def lea_rdi(self, label):
        self.buf += bytes([0x48, 0x8d, 0x3d])
        self.fixups.append((len(self.buf), label))
        self.buf += bytes(4)

    def lea_rsi(self, label):
        self.buf += bytes([0x48, 0x8d, 0x35])
        self.fixups.append((len(self.buf), label))
        self.buf += bytes(4)

    def mov_edx(self, imm):
        self.buf += bytes([0xba]) + struct.pack("<I", imm)

    def syscall(self):
        self.buf += bytes([0x0f, 0x05])

    def int3(self):
        self.buf += bytes([0xcc])

    def label(self, name):
        self.labels[name] = len(self.buf)

    def data(self, label, raw):
        while len(self.buf) % 8:
            self.buf.append(0)
        self.label(label)
        self.buf += raw

    def finish(self, at):              # at: the address of buf[0]
        for pos, label in self.fixups:
            struct.pack_into("<i", self.buf, pos, (at + self.labels[label]) - (at + pos + 4))
        return bytes(self.buf)


def code_bytes(entry):
    c = Code()
    c.mov_eax(SYS_OPEN)                # open("/dev/console", O_RDWR)
    c.lea_rdi("path")
    c.mov_esi(2)
    c.mov_edx(0)
    c.syscall()
    c.mov_to_edi_from_eax()            # write(that fd, message, len)
    c.mov_eax(SYS_WRITE)
    c.lea_rsi("message")
    c.mov_edx(len(MESSAGE))
    c.syscall()
    c.mov_eax(SYS_EXIT)                # exit(0)
    c.xor_edi()
    c.syscall()
    c.int3()                           # exit returned: a bug
    c.data("path", PATH)
    c.data("message", MESSAGE)
    return c.finish(entry)


def build():
    pagezero = struct.pack("<II16sQQQQiiII", LC_SEGMENT_64, 72, b"__PAGEZERO", 0, BASE, 0, 0, 0, 0, 0, 0)
    text_off = PAGE // 2
    entry = BASE + text_off
    body = code_bytes(entry)
    assert text_off + len(body) <= PAGE
    text = struct.pack("<II16sQQQQiiII", LC_SEGMENT_64, 72 + 80, b"__TEXT", BASE, PAGE, 0, PAGE,
                       VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE, VM_PROT_READ | VM_PROT_EXECUTE, 1, 0)
    text += struct.pack("<16s16sQQIIIIIIII", b"__text", b"__TEXT", entry, len(body), text_off, 4, 0, 0, 0x80000400,
                        0, 0, 0)
    state = [0] * 21                        # x86_thread_state64_t
    state[7] = 0                            # rsp: 0 asks XNU for its own user stack
    state[16] = entry                       # rip
    state[17] = 0x202                       # rflags
    state[18] = 0x2b                        # cs (USER64_CS)
    unixthread = struct.pack("<IIII", LC_UNIXTHREAD, 16 + 8 * 21, X86_THREAD_STATE64, 42)
    unixthread += struct.pack("<21Q", *state)
    version = struct.pack("<IIII", LC_VERSION_MIN_MACOSX, 16, 0x000E0000, 0x000E0000)
    cmds = pagezero + text + unixthread + version
    header = struct.pack("<IiiIIIII", 0xfeedfacf, CPU_TYPE_X86_64, 3, MH_EXECUTE, 4, len(cmds), MH_NOUNDEFS, 0)
    image = bytearray(header + cmds)
    image += bytes(text_off - len(image))
    image += body
    image += bytes(PAGE - len(image))
    return bytes(image)


if __name__ == "__main__":
    with open(sys.argv[1], "wb") as f:
        f.write(build())
