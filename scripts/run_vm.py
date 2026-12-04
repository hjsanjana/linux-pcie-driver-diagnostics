#!/usr/bin/env python3
"""Boot the test VM, stream its serial console and grade the results.

  run_vm.py --kernel build/kernel/vmlinuz --initrd build/initramfs.cpio.gz
            [--ndev 2] [--seed N] [--cycles 20] [--timeout 900]
            [--log build/serial.log] [--junit build/junit.xml]

The guest prints one `EDU-TEST {json}` line per check (guest/init and the
C++ suite). The run passes only if every check passes, all expected checks
were reported, the guest reached EDU-DONE and the kernel did not panic.
"""
import argparse
import json
import os
import random
import re
import subprocess
import sys
import time
import xml.etree.ElementTree as ET

# Checks the run must contain (per device for the C++ suite)
GUEST_CHECKS = ["enumeration"] + [f"probe_unwind_step{i}" for i in range(1, 10)] + [
    "probe_msi", "hotplug_surprise_removal", "unload_after_msi", "unload_after_intx",
    "load_unload_cycles", "kernel_log"]
SUITE_CHECKS = ["pci_config", "identity", "liveness", "mmio_mmap", "factorial_irq",
                "interrupts", "dma", "error_paths", "concurrency"]
PANIC_RE = re.compile(r"Kernel panic|BUG: unable|general protection fault|Oops:")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--kernel", required=True)
    ap.add_argument("--initrd", required=True)
    ap.add_argument("--ndev", type=int, default=2)
    ap.add_argument("--seed", type=int, default=random.randrange(1, 1 << 31))
    ap.add_argument("--cycles", type=int, default=20)
    ap.add_argument("--timeout", type=int, default=900)
    ap.add_argument("--log", default="build/serial.log")
    ap.add_argument("--junit")
    ap.add_argument("--json")
    ap.add_argument("--stop-on-fail", action="store_true",
                    help="kill the VM at the first failing check (mutation testing)")
    a = ap.parse_args()

    accel = "kvm" if os.access("/dev/kvm", os.R_OK | os.W_OK) else "tcg"
    cmd = ["qemu-system-x86_64", "-machine", "q35", "-accel", accel, "-cpu", "max",
           "-m", "512M", "-smp", "2", "-nographic", "-no-reboot", "-serial", "mon:stdio",
           "-kernel", a.kernel, "-initrd", a.initrd,
           "-append", f"console=ttyS0 loglevel=3 panic=-1 edu_ndev={a.ndev} "
                      f"edu_seed={a.seed} edu_cycles={a.cycles}"]
    for _ in range(a.ndev):
        cmd += ["-device", "edu"]
    print(f"booting ({accel}, {a.ndev} edu devices, seed {a.seed}): {' '.join(cmd)}", flush=True)

    os.makedirs(os.path.dirname(a.log) or ".", exist_ok=True)
    results, done, panic, info = [], False, None, []
    current, hw_error = None, None
    t0 = time.time()
    with open(a.log, "w") as log, subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                                   stdin=subprocess.DEVNULL, text=True, errors="replace") as p:
        try:
            for line in p.stdout:
                log.write(line)
                line = line.rstrip("\r\n")
                if line.startswith("EDU-TEST "):
                    r = json.loads(line[9:])
                    results.append(r)
                    mark = "PASS" if r["status"] == "PASS" else "FAIL"
                    print(f"  [{mark}] {r['test']:<26} {r['dev']:<5} {r['detail'][:110]}", flush=True)
                    if mark == "FAIL" and a.stop_on_fail:
                        p.kill()
                        break
                elif line.startswith("EDU-START "):
                    current = line[10:]
                elif line.startswith("qemu: hardware error"):
                    hw_error = line
                elif line.startswith(("EDU-BOOT", "EDU-INFO")):
                    info.append(line)
                    print(f"  {line}", flush=True)
                elif line.startswith("EDU-DONE"):
                    done = True
                elif PANIC_RE.search(line) and not panic:
                    panic = line
                    if a.stop_on_fail:
                        p.kill()
                        break
                if time.time() - t0 > a.timeout:
                    p.kill()
                    break
        finally:
            if p.poll() is None:
                p.kill()
    secs = time.time() - t0

    # Grade
    problems = []
    names = {r["test"] for r in results}
    devs = sorted({r["dev"] for r in results if r["dev"] != "-"})
    for c in GUEST_CHECKS:
        if c not in names:
            problems.append(f"missing check: {c}")
    for c in SUITE_CHECKS:
        # per device, in the MSI run and the INTx run
        n = sum(1 for r in results if r["test"] == c)
        if n < 2 * a.ndev:
            problems.append(f"check {c} ran {n} times, expected {2 * a.ndev}")
    where = f" during '{current}'" if current else ""
    if panic:
        problems.insert(0, f"kernel oops{where}: {panic.split('] ', 1)[-1]}")
    if hw_error:
        problems.insert(0, f"emulator aborted{where}: {hw_error.replace('qemu: hardware error: ', '')}")
    if not done:
        problems.append(f"guest never reached EDU-DONE{where} (hang, crash or timeout)")
    failed = [r for r in results if r["status"] != "PASS"]

    ok = not failed and not problems
    print(f"\n{len(results) - len(failed)}/{len(results)} checks passed on {a.ndev} devices "
          f"({', '.join(devs)}) in {secs:.0f} s [{accel}]")
    for r in failed:
        print(f"  FAILED {r['test']} ({r['dev']}): {r['detail']}")
    for pr in problems:
        print(f"  PROBLEM {pr}")
    print("RESULT:", "PASS" if ok else "FAIL")

    if a.json:
        with open(a.json, "w") as f:
            json.dump({"pass": ok, "seconds": secs, "accel": accel, "seed": a.seed,
                       "results": results, "problems": problems}, f, indent=2)
    if a.junit:
        suite = ET.Element("testsuite", name="edu_pci", tests=str(len(results)),
                           failures=str(len(failed) + len(problems)), time=f"{secs:.1f}")
        for r in results:
            tc = ET.SubElement(suite, "testcase", classname=f"edu_pci.{r['dev']}", name=r["test"],
                               time=f"{r['ms'] / 1000:.3f}")
            if r["status"] != "PASS":
                ET.SubElement(tc, "failure", message=r["detail"][:300])
            else:
                ET.SubElement(tc, "system-out").text = r["detail"]
        for pr in problems:
            ET.SubElement(ET.SubElement(suite, "testcase", classname="edu_pci.run", name="completeness"),
                          "failure", message=pr)
        ET.ElementTree(suite).write(a.junit, encoding="utf-8", xml_declaration=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
