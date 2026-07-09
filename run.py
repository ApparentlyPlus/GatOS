#!/usr/bin/env python3

import os
import re
import sys
import shutil
import signal
import argparse
import subprocess
from pathlib import Path
from typing import List, Dict, Optional, Tuple
from multiprocessing import Pool, cpu_count

# Configuration & Constants

if os.name == 'nt':
    os.system("color")

NC = '\033[0m'
GREEN = '\033[1;32m'
RED = '\033[1;31m'
YELLOW = '\033[1;33m'
BLUE = '\033[1;34m'
CYAN = '\033[1;36m'

if os.name == 'nt':
    OS_NAME = "win"
    EXE_EXT = ".exe"
elif sys.platform == "linux":
    OS_NAME = "linux"
    EXE_EXT = ""
elif sys.platform == "darwin":
    OS_NAME = "macos"
    EXE_EXT = ""
else:
    sys.stderr.write(f"{RED}[FATAL] Unsupported OS: {sys.platform}{NC}\n")
    sys.exit(1)

ROOT_DIR = Path(__file__).parent.resolve()
BASE_TOOLCHAIN_DIR = ROOT_DIR / "toolchain"
PLATFORM_TOOLCHAIN_DIR = BASE_TOOLCHAIN_DIR / f"x86_64-{OS_NAME}"
GRUB_DIR = PLATFORM_TOOLCHAIN_DIR / "grub"

# UPDATED PATHS FOR NEW STRUCTURE
SRC_DIR = ROOT_DIR / "src"
HEADER_DIR = ROOT_DIR / "src"
BUILD_DIR = ROOT_DIR / "build"
DIST_DIR = ROOT_DIR / "dist/x86_64"
ISO_DIR = ROOT_DIR / "targets/x86_64/iso"

UEFI_DIR = ISO_DIR / "EFI/BOOT"
UEFI_GRUB = UEFI_DIR / "BOOTX64.EFI"
GRUB_CFG = ISO_DIR / "boot/grub/grub.cfg"
KERNEL_BIN = DIST_DIR / "kernel.bin"
DEBUG_LOG = ROOT_DIR / "debug.log"

# Toolchain Paths

if not PLATFORM_TOOLCHAIN_DIR.exists():
    sys.stderr.write(f"{RED}[FATAL] Toolchain not found at: {PLATFORM_TOOLCHAIN_DIR}\n")
    sys.stderr.write(f"{YELLOW}Please run 'python setup.py' to install the toolchain.{NC}\n")
    sys.exit(1)

CC = PLATFORM_TOOLCHAIN_DIR / "gcc" / "bin" / f"x86_64-elf-gcc{EXE_EXT}"
LD = PLATFORM_TOOLCHAIN_DIR / "gcc" / "bin" / f"x86_64-elf-ld{EXE_EXT}"
STRIP = PLATFORM_TOOLCHAIN_DIR / "gcc" / "bin" / f"x86_64-elf-strip{EXE_EXT}"
GRUB_MKSTANDALONE = GRUB_DIR / f"grub-mkstandalone{EXE_EXT}"
GRUB_MKRESCUE_CMD = GRUB_DIR / f"grub-mkrescue{EXE_EXT}"

if OS_NAME == "win":
    QEMU_EXEC = PLATFORM_TOOLCHAIN_DIR / "qemu" / f"qemu-system-x86_64{EXE_EXT}"
    XORRISO_EXEC = None
    GRUB_MODULE_DIR = GRUB_DIR / "x86_64-efi"
    GRUB_FONT_PATH = None
elif OS_NAME == "linux":
    QEMU_EXEC = PLATFORM_TOOLCHAIN_DIR / "qemu" / "QEMU-x86_64.AppImage"
    XORRISO_EXEC = PLATFORM_TOOLCHAIN_DIR / "xorriso" / "xorriso"
    GRUB_MODULE_DIR = GRUB_DIR / "x86_64-efi"
    GRUB_FONT_PATH = GRUB_DIR / "unicode.pf2"
elif OS_NAME == "macos":
    QEMU_EXEC = PLATFORM_TOOLCHAIN_DIR / "qemu" / "bin" / "qemu-system-x86_64"
    XORRISO_EXEC = PLATFORM_TOOLCHAIN_DIR / "xorriso" / "xorriso"
    GRUB_MODULE_DIR = GRUB_DIR / "x86_64-efi"
    GRUB_FONT_PATH = GRUB_DIR / "unicode.pf2"

# Compiler Flags & Profiles

# Now with DCE!
CFLAGS_BASE = ["-m64", "-ffreestanding", "-nostdlib", "-fno-pic", "-mcmodel=kernel", "-mno-red-zone", "-ffunction-sections", "-fdata-sections", f"-I{HEADER_DIR}"]
KERNEL_FPU_RESTRICTIONS = ["-mno-sse", "-mno-sse2", "-mno-mmx", "-mno-80387"]

# Files whose functions run (or are called) from interrupt context and must
# never emit SSE instructions — corrupting the interrupted thread's XMM state.
# Everything NOT in this set is free to use floats and SSE normally.
KERNEL_INTERRUPT_PATH = {
    "arch/x86_64/cpu/interrupts.c",    # interrupt_dispatcher
    "kernel/sys/scheduler.c",          # sched_schedule, fpu_nm_handler
    "kernel/sys/timers.c",             # timer_handler (registered IRQ)
    "kernel/drivers/keyboard.c",       # keyboard_handler (registered IRQ)
    "kernel/drivers/xhci.c",           # xhci_irq_handler (registered IRQ)
    "tests/test_timers.c",             # test IRQ callbacks
    "kernel/memory/vmm.c",             # vmm_find_mapped_object, vmm_map_page (demand paging)
    "kernel/memory/pmm.c",             # pmm_alloc, pmm_free (demand paging)
    "klibc/avl.c",                     # called by vmm.c for VMA tree operations
}
CPPFLAGS = [f"-I{HEADER_DIR}", f"-Wa,-I{HEADER_DIR}", "-D__ASSEMBLER__"]
LDFLAGS = ["-n", "-nostdlib", "--gc-sections", f"-T{ROOT_DIR / 'targets/x86_64/linker.ld'}", "--no-relax", "-g"]

# Optimization Levels
CFLAGS_FAST = ["-O2", "-fomit-frame-pointer", "-fpredictive-commoning", "-fstrict-aliasing"]
CFLAGS_VFAST = ["-O3", "-fpredictive-commoning", "-fstrict-aliasing", "-fno-delete-null-pointer-checks", "-fomit-frame-pointer", "-fno-stack-protector"]

# Profile Definitions
BUILD_PROFILES = {
    "default": {
        "flags": [],
        "confirm": False
    },
    "test": {
        "flags": CFLAGS_FAST + ["-DTEST_BUILD"],
        "confirm": False
    },
    "fast": {
        "flags": CFLAGS_FAST,
        "confirm": False
    },
    "vfast": {
        "flags": CFLAGS_VFAST,
        "confirm": True,
        "msg": "WARNING: 'vfast' uses aggressive optimizations (-O3, -fno-stack-protector) which may cause unexpected kernel behavior or instability."
    }
}

# Core Functions

def run_cmd(cmd: List[str | Path], cwd: Optional[Path] = None, env: Optional[Dict] = None, check: bool = True, timeout: int = None) -> bool:
    cmd_str = [str(c) for c in cmd]
    print(f"{BLUE}>>> {' '.join(cmd_str)}{f' (in {cwd})' if cwd else ''}{NC}")

    run_env = os.environ.copy()
    if env: run_env.update(env)

    # Run in its own process group (not just subprocess.run's default child
    # PID) so a timeout can kill the whole tree. This matters for QEMU on
    # Linux specifically: the toolchain ships it as an AppImage, which
    # mounts itself via FUSE and forks the real qemu-system-x86_64 as a
    # child - killing only the launcher PID leaves that child (and the FUSE
    # mount) running forever, holding this script's stdout open so anything
    # piping our output (e.g. `| tail`) hangs indefinitely.
    try:
        proc = subprocess.Popen(cmd_str, cwd=cwd, env=run_env, text=True, start_new_session=True)
    except FileNotFoundError:
        sys.stderr.write(f"{RED}[FATAL] Executable not found: {cmd_str[0]}{NC}\n")
        sys.exit(1)

    try:
        ret = proc.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        # os.killpg is Unix-only; on Windows kill the whole tree via taskkill,
        # otherwise the QEMU child survives and poisons every later run
        if OS_NAME == "win":
            subprocess.run(["taskkill", "/PID", str(proc.pid), "/T", "/F"],
                           capture_output=True, check=False)
        else:
            try:
                os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
            except ProcessLookupError:
                pass
        proc.wait()
        _reap_appimage_fuse_mounts(cmd_str)
        sys.stderr.write(f"\n{YELLOW}[WARN] Process timed out after {timeout}s (This is expected for timeout tests).{NC}\n")
        return False

    _reap_appimage_fuse_mounts(cmd_str)

    if ret != 0:
        sys.stderr.write(f"{RED}[ERROR] Command failed with exit code {ret}{NC}\n")
        if check: sys.exit(ret)
        return False
    return True

def _reap_appimage_fuse_mounts(cmd_str: List[str]):
    # The QEMU AppImage's launcher mounts itself via a `dwarfs` FUSE daemon
    # that double-forks and re-parents to PID 1 (or the user's systemd
    # instance) immediately on mount - it is never in our process group, so
    # killpg above can never reach it even though it spawned from our child.
    # Left alive, it keeps stdout/stderr open forever (it inherits our fds),
    # which hangs anything piping this script's output (e.g. `| tail`),
    # indefinitely, even after the launcher and qemu-system-x86_64 are both
    # long dead. Only relevant on Linux, and only for the AppImage launcher.
    if OS_NAME != "linux": return
    if not any("AppImage" in c for c in cmd_str): return
    try:
        result = subprocess.run(["pgrep", "-f", "dwarfs .*QEMU-x86_64.AppImage"],
                                 capture_output=True, text=True, check=False)
        for pid_str in result.stdout.split():
            try:
                os.kill(int(pid_str), signal.SIGKILL)
            except (ValueError, ProcessLookupError, PermissionError):
                pass
    except FileNotFoundError:
        pass  # pgrep not available; best-effort cleanup only

def get_kernel_version() -> str:
    pattern = re.compile(r'KERNEL_VERSION\s*=\s*"([^"]*)"')
    for directory in {SRC_DIR, HEADER_DIR}:
        for file in directory.rglob("*.[chS]"):
            try:
                match = pattern.search(file.read_text(errors="ignore"))
                if match: return match.group(1)
            except Exception: pass
    return "v0.0.0-unknown"

def fix_unix_permissions():
    if OS_NAME == "win": return
    print(f"{YELLOW}[INFO] Ensuring toolchain permissions...{NC}")
    subprocess.run(["chmod", "-R", "+x", str(BASE_TOOLCHAIN_DIR)], check=False, capture_output=True)

def compile_worker(job):
    compiler, src, obj, flags = job
    obj.parent.mkdir(parents=True, exist_ok=True)
    cmd = [str(compiler), "-c", *flags, str(src), "-o", str(obj)]
    result = subprocess.run(cmd, text=True, capture_output=True)
    return f"{RED}[FAIL] {src.name}:{NC}\n{result.stderr}" if result.returncode != 0 else f"{BLUE}[OK] {src.name}{NC}"

def is_userspace(src: Path) -> bool:
    rel = src.relative_to(SRC_DIR)
    rel_str = rel.as_posix()
    return rel_str.startswith("ulibc/") or rel_str == "kernel/uproc.c"

def is_interrupt_path(src: Path) -> bool:
    rel = src.relative_to(SRC_DIR).as_posix()
    return rel in KERNEL_INTERRUPT_PATH

# Capability flags (see src/kernel/caps.h for the implication contract appa
# and GatOS share). Default mirrors the historical "full build" behavior:
# everything on, framebuffer output, hotplug-capable USB keyboard. Pass
# tokens like "nomem", "nothreads", "noinput", "time", "serial",
# "kbd=default" / "kbd=external" / "kbd=hotplug" on the run.py command line
# to test a stripped-down configuration instead.
DEFAULT_CAPS = {"mem": True, "threads": True, "input": True, "time": False, "output": "framebuffer", "kbd": "hotplug"}

def caps_defines(caps: Dict) -> List[str]:
    d = []
    if caps["mem"]:     d.append("-DGATA_CAP_MEM")
    if caps["threads"]: d.append("-DGATA_CAP_THREADS")
    if caps["input"]:   d.append("-DGATA_CAP_INPUT")
    if caps.get("time"): d.append("-DGATA_CAP_TIME")
    d.append("-DGATA_OUTPUT_SERIAL" if caps["output"] == "serial" else "-DGATA_CAP_FRAMEBUFFER")
    d.append({"default": "-DGATA_KBD_DEFAULT", "external": "-DGATA_KBD_EXTERNAL", "hotplug": "-DGATA_KBD_HOTPLUG"}[caps["kbd"]])
    return d

def compile_sources(c_files: List[Path], asm_files: List[Path], profile_name: str, caps: Dict) -> bool:
    profile = BUILD_PROFILES.get(profile_name, BUILD_PROFILES["default"])
    
    if profile.get("confirm", False):
        print(f"{RED}{profile['msg']}{NC}")
        try:
            sys.stdout.flush()
            response = input(f"{YELLOW}Do you want to proceed? (y/N): {NC}").strip().lower()
            if response != 'y':
                print(f"{RED}[ABORT] Build cancelled by user.{NC}")
                sys.exit(0)
        except KeyboardInterrupt:
            print(f"\n{RED}[ABORT] Build cancelled.{NC}")
            sys.exit(0)

    print(f"{YELLOW}[INFO] Starting parallel compilation (Profile: {profile_name.upper()})...{NC}")

    caps_d = caps_defines(caps)
    print(f"{CYAN}[INFO] Capabilities: {' '.join(caps_d)}{NC}")

    jobs = []
    for src in c_files:
        src_flags = CFLAGS_BASE + profile["flags"] + caps_d
        if not is_userspace(src):
            # Kernel code gets LTO for better DCE
            if OS_NAME != "macos":
                src_flags += ["-flto"]

            # Only restrict SSE/FPU in files whose code runs from interrupt context.
            # Everything else (kmain, kernel threads, drivers init, libc, etc.) can
            # use floats and SSE freely, the lazy FPU mechanism handles state save/restore.
            if is_interrupt_path(src):
                src_flags += KERNEL_FPU_RESTRICTIONS
        else:
            # Userspace code gets math optimizations
            src_flags += ["-ffast-math"]
        jobs.append((CC, src, BUILD_DIR / src.relative_to(SRC_DIR).with_suffix(".o"), src_flags))
    for src in asm_files:
        jobs.append((CC, src, BUILD_DIR / src.relative_to(SRC_DIR).with_suffix(".o"), CPPFLAGS + caps_d))

    with Pool(processes=cpu_count()) as pool:
        results = pool.map(compile_worker, jobs)
        pool.close()
        pool.join()

    errors = [r for r in results if "[FAIL]" in r]
    for res in results:
        if "[FAIL]" in res: sys.stderr.write(res + "\n")

    if errors:
        sys.stderr.write(f"{RED}[FATAL] Compilation failed for {len(errors)} files.{NC}\n")
        sys.exit(1)
    print(f"{GREEN}[INFO] Compilation successful.{NC}")
    return True

def link_kernel(obj_files: List[Path]):
    DIST_DIR.mkdir(parents=True, exist_ok=True)
    
    if OS_NAME == "macos":
        run_cmd([LD, *LDFLAGS, "-o", KERNEL_BIN] + [str(f) for f in obj_files])
    else:
        linker_script = ROOT_DIR / "targets/x86_64/linker.ld"
        gcc_link_flags = [
            "-nostdlib",
            "-flto",
            "-g",
            f"-Wl,-n,--gc-sections,--no-relax,-T{linker_script}"
        ]
        run_cmd([CC, *gcc_link_flags, "-o", KERNEL_BIN] + [str(f) for f in obj_files])
        
    run_cmd([STRIP, str(KERNEL_BIN)])

def make_uefi_grub():
    UEFI_DIR.mkdir(parents=True, exist_ok=True)
    run_cmd([GRUB_MKSTANDALONE, f"--directory={GRUB_MODULE_DIR}", "--format=x86_64-efi", f"--output={UEFI_GRUB}", "--locales=", "--fonts=", f"boot/grub/grub.cfg={GRUB_CFG}"])

def make_iso(output_iso: Path):
    (ISO_DIR / "boot").mkdir(parents=True, exist_ok=True)
    shutil.copy2(KERNEL_BIN, ISO_DIR / "boot/kernel.bin")
    print(f"{YELLOW}[INFO] Creating hybrid ISO: {output_iso}{NC}")

    if OS_NAME in ["linux", "macos"]:
        if not GRUB_FONT_PATH.exists():
            sys.stderr.write(f"{RED}[FATAL] Unicode font missing at {GRUB_FONT_PATH}{NC}\n")
            sys.exit(1)
            
        cmd = [
            "./grub-mkrescue",
            f"--xorriso={XORRISO_EXEC}",
            "--fonts=unicode",
            "--themes=",
            "-o", str(output_iso),
            str(ISO_DIR)
        ]
        # Runs inside GRUB_DIR to satisfy internal relative paths on macOS/Linux
        run_cmd(cmd, cwd=GRUB_DIR)
        
    else:
        # Windows Logic (Absolute paths, C++ wrapper)
        if not GRUB_MKRESCUE_CMD.exists():
            sys.stderr.write(f"{RED}[FATAL] grub-mkrescue wrapper not found at: {GRUB_MKRESCUE_CMD}{NC}\n")
            sys.exit(1)
        
        cmd = [
            str(GRUB_MKRESCUE_CMD.resolve()),
            "-d", str(GRUB_DIR.resolve()),
            "-o", str(output_iso.resolve()),
            str(ISO_DIR.resolve())
        ]
        run_cmd(cmd, cwd=GRUB_DIR, check=True)

def build_iso(c_src: List[Path], asm_src: List[Path], obj_files: List[Path], iso_name: str, profile: str, caps: Dict):
    if compile_sources(c_src, asm_src, profile, caps):
        link_kernel(obj_files)
        make_uefi_grub()
        make_iso(DIST_DIR / iso_name)

def clean():
    print(f"{YELLOW}[INFO] Cleaning build artifacts...{NC}")
    for p in (BUILD_DIR, DIST_DIR.parent):
        if p.exists(): shutil.rmtree(p)
    if (ISO_DIR / "boot/kernel.bin").exists(): (ISO_DIR / "boot/kernel.bin").unlink()
    if UEFI_GRUB.exists(): UEFI_GRUB.unlink()
    if UEFI_DIR.exists() and not any(UEFI_DIR.iterdir()): UEFI_DIR.rmdir()
    if DEBUG_LOG.exists(): DEBUG_LOG.unlink()
    print(f"{GREEN}[INFO] Clean complete.{NC}")

def verify_environment() -> bool:
    print(f"{YELLOW}[INFO] Verifying environment...{NC}")
    fix_unix_permissions()
    missing = []
    tools = {"QEMU": QEMU_EXEC, "GCC": CC, "LD": LD, "STRIP": STRIP, "GRUB Standalone": GRUB_MKSTANDALONE, "GRUB Rescue": GRUB_MKRESCUE_CMD}
    if OS_NAME in ["linux", "macos"]: tools["Xorriso"] = XORRISO_EXEC
    for name, path in tools.items():
        if path and not path.exists(): missing.append(f"{name} ({path})")
    if missing:
        sys.stderr.write(f"{RED}[ERROR] Missing dependencies:{NC}\n")
        for m in missing: sys.stderr.write(f"- {m}\n")
        return False
    print(f"{GREEN}[INFO] Environment OK.{NC}")
    return True

def find_iso_file() -> Optional[Path]:
    if not DIST_DIR.exists(): return None
    isos = list(DIST_DIR.glob("GatOS-*.iso"))
    if not isos: return None
    isos.sort(key=lambda p: p.stat().st_mtime, reverse=True)
    return isos[0]

# Parse headless and timeout options

def parse_timeout(val: str) -> Optional[int]:
    """Parses 10s, 2m, 1h into seconds."""
    match = re.match(r"^(\d+)([smh])$", val)
    if not match:
        sys.stderr.write(f"{YELLOW}[WARN] Invalid timeout format '{val}'. Ignoring. Use 10s, 5m, etc.{NC}\n")
        return None
    num, unit = int(match.group(1)), match.group(2)
    if unit == 's': return num
    if unit == 'm': return num * 60
    if unit == 'h': return num * 3600
    return None

def run_qemu(iso_file: Path, headless: bool = False, timeout: Optional[int] = None):
    print(f"{GREEN}[SUCCESS] Starting QEMU with {iso_file.name}...{NC}")
    print(f"{CYAN}   > Mode: {'Headless' if headless else 'GUI'}")
    print(f"   > Timeout: {f'{timeout} seconds' if timeout else 'None'}{NC}")
    
    qemu_cmd = [str(QEMU_EXEC)]
    if OS_NAME == "linux": qemu_cmd.append("qemu-system-x86_64")
    
    # QEMU Flags. 3 serial ports: COM1 (mon:stdio - boot stage markers, and
    # real program stdout when built with GATA_OUTPUT_SERIAL), COM2 (kernel's
    # own internal debug.log), COM3 (userspace debug channel, ulibc/debug.h).
    args = [
        "-cdrom", str(iso_file),
        "-serial", "mon:stdio",
        "-serial", f"file:{DEBUG_LOG}",
        "-serial", f"file:{ROOT_DIR / 'user-debug.log'}",
        "-cpu", "kvm64,+smep,+smap"
    ]
    
    if headless:
        args.append("-nographic")
    
    qemu_cmd.extend(args)
    
    # We use run_cmd but need to handle the fact that timeout might kill it cleanly
    run_cmd(qemu_cmd, check=False, timeout=timeout)
    
    if timeout:
        print(f"{GREEN}[INFO] QEMU session ended (Timeout enforced).{NC}")

def print_help():
    print(f"""
{GREEN}GatOS Build System{NC}
{CYAN}Usage: python run.py [COMMAND] [BUILD PROFILE] [RUN OPTIONS]{NC}

{YELLOW}Commands:{NC}
  {GREEN}all{NC}       Clean, Build, and Run (Default if no command specified)
  {GREEN}build{NC}     Build the ISO only
  {GREEN}clean{NC}     Remove all build artifacts
  {GREEN}help{NC}      Show this help menu

{YELLOW}Build Profiles (Optional):{NC}
  {GREEN}default{NC}   Standard debug build
  {GREEN}test{NC}      Defines -DTEST_BUILD
  {GREEN}fast{NC}      -O2 optimizations
  {GREEN}vfast{NC}     -O3 aggressive optimizations (Requires confirmation)

{YELLOW}Run Options (QEMU):{NC}
  {GREEN}headless{NC}      Run QEMU without a GUI (uses -nographic)
  {GREEN}timeout=XX{NC}    Kill QEMU after XX duration (e.g., 10s, 2m, 1h)

{YELLOW}Capability Flags (Optional, default is a full build):{NC}
  {GREEN}nomem{NC}         Strip slab/VMM/heap (no heap at all)
  {GREEN}nothreads{NC}     Strip scheduler/process/TTY/dashboard/syscalls (kernel or
              user, doesn't matter - both need the same stack). Falls
              back to the static, allocation-free framebuffer console.
  {GREEN}noinput{NC}       Strip keyboard/PS2/USB input entirely
  {GREEN}time{NC}          Force -DGATA_CAP_TIME (the clock floor without threads/input)
  {GREEN}serial{NC}        Output to COM1 instead of the framebuffer
  {GREEN}kbd=XX{NC}        default | external | hotplug (hotplug implies external,
              default, and threads - the hotplug watch runs as a thread)

{BLUE}Examples:{NC}
  python run.py all vfast headless
  python run.py build test
  python run.py all timeout=30s
    """)

# Entry Point

def main():
    parser = argparse.ArgumentParser(description="GatOS Build System", add_help=False)
    parser.add_argument("args", nargs="*", help="Flexible arguments")
    args_parsed = parser.parse_args()
    user_args = args_parsed.args

    # State
    command = "all"
    build_profile = "default"
    run_headless = False
    run_timeout = None
    caps = dict(DEFAULT_CAPS)
    kbd_explicit = False

    valid_commands = {"all", "build", "clean", "help"}
    valid_build_profiles = set(BUILD_PROFILES.keys())
    valid_kbd = {"default", "external", "hotplug"}

    # Improved Parser
    for arg in user_args:
        arg_lower = arg.lower()

        if arg_lower == "help":
            print_help()
            sys.exit(0)
        elif arg_lower in valid_commands:
            command = arg_lower
        elif arg_lower in valid_build_profiles:
            build_profile = arg_lower
        elif arg_lower == "headless":
            run_headless = True
        elif arg_lower.startswith("timeout="):
            run_timeout = parse_timeout(arg_lower.split("=")[1])
        elif arg_lower == "nomem":
            caps["mem"] = False
        elif arg_lower == "nothreads":
            caps["threads"] = False
        elif arg_lower == "noinput":
            caps["input"] = False
        elif arg_lower == "time":
            caps["time"] = True
        elif arg_lower == "serial":
            caps["output"] = "serial"
        elif arg_lower.startswith("kbd="):
            kbd = arg_lower.split("=", 1)[1]
            if kbd in valid_kbd:
                caps["kbd"] = kbd
                kbd_explicit = True
            else:
                print(f"{YELLOW}[WARN] Invalid kbd level '{kbd}'. Use default|external|hotplug. Ignoring.{NC}")
        else:
            print(f"{YELLOW}[WARN] Unknown argument '{arg}', ignoring.{NC}")

    # DEFAULT_CAPS' kbd=hotplug exists to match the historical "full build"
    # default when nothing is passed - but it forces threads/mem back on
    # (see below), which would silently undo an explicit nomem/nothreads if
    # left alone. Only keep it if the user actually asked for it; otherwise
    # fall back to the plain PS/2-only level so a strip request actually
    # strips.
    if not kbd_explicit and (not caps["mem"] or not caps["threads"] or not caps["input"]):
        caps["kbd"] = "default"

    # Implications mirror src/kernel/caps.h, applied here too so an explicit
    # config like "nothreads kbd=hotplug" doesn't silently produce an
    # inconsistent build - the user asked for hotplug, which needs threads,
    # so give it threads back rather than failing later at link time.
    if caps["kbd"] == "hotplug":
        if not caps["threads"]:
            print(f"{YELLOW}[WARN] kbd=hotplug needs a scheduler (it runs as a thread) - re-enabling threads.{NC}")
        caps["threads"] = True
    if caps["kbd"] in ("external", "hotplug"):
        if not caps["mem"] or not caps["input"]:
            print(f"{YELLOW}[WARN] kbd={caps['kbd']} needs a heap and input - re-enabling both.{NC}")
        caps["mem"] = True
        caps["input"] = True
    if caps["threads"] and not caps["mem"]:
        print(f"{YELLOW}[WARN] threads need a heap (scheduler/process/TTY all allocate) - re-enabling mem.{NC}")
        caps["mem"] = True
    if (caps["threads"] or caps["input"]) and not caps["mem"]:
        print(f"{YELLOW}[WARN] ACPI/APIC/timers (needed for the scheduler tick or keyboard IRQ routing) map tables through the VMM - re-enabling mem.{NC}")
        caps["mem"] = True

    if command == "clean":
        clean()
        return

    if not verify_environment(): sys.exit(1)

    c_src = list(SRC_DIR.rglob("*.c"))
    asm_src = list(SRC_DIR.rglob("*.S"))
    obj_files = [BUILD_DIR / f.relative_to(SRC_DIR).with_suffix(".o") for f in c_src + asm_src]
    iso_name = f"GatOS-{"Test-Build-" if build_profile == "test" else ""}{get_kernel_version()}.iso"

    if command == "build":
        clean()
        build_iso(c_src, asm_src, obj_files, iso_name, build_profile, caps)
    elif command == "all":
        try: clean()
        except Exception: pass
        build_iso(c_src, asm_src, obj_files, iso_name, build_profile, caps)

        iso = find_iso_file()
        if iso:
            run_qemu(iso, headless=run_headless, timeout=run_timeout)
        else:
            sys.stderr.write(f"{RED}[ERROR] ISO file not found after build.{NC}\n")
            sys.exit(1)

if __name__ == "__main__":
    main()
