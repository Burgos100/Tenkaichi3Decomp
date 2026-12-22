#!/usr/bin/env python3
"""Refuses to package a program for a console that names a folder it has no business in, or that asks the system for
more than a game does.  ps3check.py bt3.elf EBOOT.BIN.dat   (needs ppu-objdump)

Folders: its own (installed, or as a disc), the USB drives and the hard disk's root for BT3_REGISTRO (ps3paths.c), and
the users' folders for the saves (plat_mc.c). System calls: threads, locks, time, memory, terminal, network, files;
not those that read or write the system's memory (6-11), start other programs, or mount and format drives (835 on)."""
import re
import subprocess
import sys

FOLDERS = re.compile(rb"/dev_hdd0/?|/dev_hdd0/game/BT3P00001/USRDIR|/dev_hdd0/home(/00000001)?|/dev_usb%03d|"
                     rb"/(dev_bdvd|app_home)/PS3_GAME/USRDIR")
CALLS = {*range(41, 49), *range(90, 95), *range(100, 105), 114, *range(141, 148), 330, 337, 348, 349, 352, 402, 403,
         *range(700, 715), *range(801, 835)}

SYSTEM_MEMORY = set(range(6, 12))


def folders(data):
    named = set(re.findall(rb"[ -~]*(?:/dev_|/app_home|/host_root)[ -~]*", data))
    return sorted(name.decode() for name in named if not FOLDERS.fullmatch(name))


def calls(listing):
    """(number, function) of each system call that is not in CALLS. The number is the last constant put in r11 above
    it; where the compiler placed that elsewhere, one of the function's constants has to be a number in CALLS."""
    function = number = None
    constants, asked = set(), []

    def refused():
        return [(n, function) for n in asked if n not in CALLS and (n in SYSTEM_MEMORY or not constants & CALLS)]

    for line in listing:
        if line.endswith(">:\n"):
            yield from refused()
            function, number, constants, asked = line.split("<")[1][:-3], None, set(), []
        elif match := re.search(r"\tli +r(\d+),(-?\d+)", line):
            constants.add(int(match[2]))
            number = int(match[2]) if match[1] == "11" else number
        elif re.search(r"\tsc\b", line):
            asked.append(number)
    yield from refused()


def main():
    assert folders(b"x\0/dev_usb%03d\0/dev_flash/a\0") == ["/dev_flash/a"]
    assert list(calls(["0 <.f>:\n", " 0:\tli      r4,141\n", " 4:\tli      r11,7\n", " 8:\tsc\n"])) == [(7, ".f")]
    assert not list(calls(["0 <.f>:\n", " 0:\tsc\n", " 4:\tli      r11,141\n"]))
    bad = [f"{path}: {name}" for path in sys.argv[1:] for name in folders(open(path, "rb").read())]
    dump = subprocess.Popen(["ppu-objdump", "-d", "--no-show-raw-insn", sys.argv[1]], stdout=subprocess.PIPE, text=True)
    listing = dump.stdout.readlines()
    assert dump.wait() == 0 and any("\tsc" in line for line in listing), "ppu-objdump found no system calls"
    bad += [f"{sys.argv[1]}: system call {number} in {function}" for number, function in calls(listing)]
    if bad:
        sys.exit("NOT PACKAGED, not allowed on a console (port/tools/ps3check.py):\n  " + "\n  ".join(bad))
    print("console check: folders and system calls are a game's own")


main()
