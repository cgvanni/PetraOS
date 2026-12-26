"""Paths and patterns used by the whole test suite."""
import os, re


ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
QEMU_DIR = os.environ.get("QEMU_DIR", r"C:\Program Files\qemu")

PROMPT = re.compile(r"Petra [A-Za-z]:\\[^\r\n>]*> ")
# QEMU -device model -> the name kernel/drivers/e1000.c prints for it
NIC_MODELS = {"e1000e": "Intel 82574L", "e1000": "Intel 82540EM", "igb": "Intel 82576"}


INFO = re.compile(r"MB/s|GFLOP|speed-?up|MB allocated|MB mapped|state preserved|XCR0|CPUs?\b.*(AVX|APIC)|switch(es)? |us median|CPU changes|rounds on average|us per thread", re.I)
