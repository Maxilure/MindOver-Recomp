#!/usr/bin/env python3
"""
read_windows_crash.py -- name the functions in a player's Windows crash report

A player's PC has no crash_mom.pdb, so a crash-*.txt from a build before
2026-12-23 lists only raw addresses ("Crash Mind over Mutant!0x7FF655E719DF"),
and Windows loads the program at a different place each start. (Newer builds
write the names themselves: src/crash_report.cpp DescribeForPlayers.)

With the SAME program file at hand (from the release's or test build's zip)
the names come back:

  1. WHERE WAS IT LOADED? Windows loads programs at multiples of 64 KB. Every
     address in a call stack except the first is a return address, so the
     bytes right before it must be a CALL instruction. Trying every possible
     load address, exactly one makes that true for all of them.
  2. WHICH FUNCTION? The .pdata section lists where every function starts and
     ends (Windows needs it to unwind the stack).
  3. WHAT IS IT CALLED? The program contains the recompiler's table of
     {address in the game, function pointer}: that gives sub_XXXXXXXX.
     Functions not in the table are the port's own ("ours").

Usage:
  python3 tools/read_windows_crash.py "Crash Mind over Mutant.exe" crash-*.txt

First used on GitHub issue #42's three reports (docs/findings/26 section 75).
"""
import bisect
import re
import struct
import sys

GAME_CODE = range(0x820B0000, 0x824D2000)  # the game's own code (docs/findings/01)


class Exe:
    """The parts of a 64-bit Windows program (PE file) this tool needs."""

    def __init__(self, path):
        self.data = open(path, "rb").read()
        d = self.data
        pe = struct.unpack_from("<I", d, 0x3C)[0]  # offset of the PE header
        if d[pe:pe + 4] != b"PE\0\0":
            sys.exit(f"{path}: not a Windows program")
        count = struct.unpack_from("<H", d, pe + 6)[0]
        optional = struct.unpack_from("<H", d, pe + 20)[0]
        self.image_base = struct.unpack_from("<Q", d, pe + 48)[0]
        self.size = struct.unpack_from("<I", d, pe + 80)[0]
        self.sections = {}  # name -> (address in memory, size there, offset in the file, size there)
        for i in range(count):
            at = pe + 24 + optional + 40 * i
            name = d[at:at + 8].rstrip(b"\0").decode("ascii", "replace")
            vsize, vaddr, rsize, roff = struct.unpack_from("<IIII", d, at + 8)
            self.sections[name] = (vaddr, vsize, roff, rsize)
        # .pdata: {start, end, unwind info} per function, sorted by start.
        vaddr, vsize, roff, _ = self.sections[".pdata"]
        entries = [struct.unpack_from("<III", d, roff + 12 * i) for i in range(vsize // 12)]
        self.functions = [(start, end) for start, end, _ in entries if start]
        self.starts = [start for start, _ in self.functions]
        self.names = self._game_functions()

    def read(self, rva, n):
        for vaddr, vsize, roff, rsize in self.sections.values():
            if vaddr <= rva < vaddr + min(vsize, rsize):
                return self.data[roff + rva - vaddr:roff + rva - vaddr + n]
        return b""

    def _game_functions(self):
        """The recompiler's table: pairs of 8-byte words {game address, pointer into .text}."""
        text, text_size = self.sections[".text"][:2]
        low, high = self.image_base + text, self.image_base + text + text_size
        names = {}
        for section in (".data", ".rdata"):
            _, vsize, roff, rsize = self.sections[section]
            size = min(vsize, rsize) // 8 * 8
            words = struct.unpack(f"<{size // 8}Q", self.data[roff:roff + size])
            for guest, host in zip(words, words[1:]):
                if guest in GAME_CODE and guest % 4 == 0 and low <= host < high:
                    names[host - self.image_base] = guest
        return names

    def after_a_call(self, rva):
        """Do the bytes before `rva` end with a CALL (direct, or through a register / memory)?"""
        b = self.read(rva - 7, 7)
        if len(b) < 7:
            return False
        if b[2] == 0xE8:  # call rel32
            return True
        # call r/m64 = FF /2, 2 to 7 bytes long
        return any(b[i] == 0xFF and b[i + 1] & 0x38 == 0x10 for i in (0, 1, 3, 4, 5))

    def describe(self, rva):
        i = bisect.bisect_right(self.starts, rva) - 1
        if i < 0 or rva >= self.functions[i][1]:
            return "(no function)"
        start = self.functions[i][0]
        guest = self.names.get(start)
        name = f"sub_{guest:08X}" if guest else f"ours (starts at +0x{start:X})"
        return f"{name} +0x{rva - start:X}"


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    exe = Exe(sys.argv[1])
    for path in sys.argv[2:]:
        text = open(path, errors="replace").read()
        print(f"== {path}")
        for line in text.splitlines()[:3]:
            print("   " + line)
        frames = [int(a, 16) for a in re.findall(r"#\d+\s+Crash Mind over Mutant!0x([0-9A-Fa-f]+)", text)]
        if not frames:
            print("   (no unnamed frames of the game's program)")
            continue
        returns = frames[1:]
        lowest = max(0, (max(frames) - exe.size)) & ~0xFFFF
        best = max(range(lowest, min(frames) + 1, 0x10000),
                   key=lambda base: sum(exe.after_a_call(a - base) for a in returns))
        fits = sum(exe.after_a_call(a - best) for a in returns)
        print(f"   loaded at 0x{best:X}: {fits} of {len(returns)} return addresses follow a call"
              + ("" if fits == len(returns) else "  <- NOT ALL: is this the same build?"))
        for i, address in enumerate(frames):
            print(f"   #{i:<2} +0x{address - best:<8X} {exe.describe(address - best)}")


if __name__ == "__main__":
    main()
