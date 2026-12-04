#!/usr/bin/env python3
"""Mutation testing: inject realistic driver bugs and prove the VM suite catches them.

For each entry in bugs/mutations.json the driver source is copied, the bug
is injected, the module and initramfs are rebuilt and the VM is booted with
--stop-on-fail. A mutant that boots through the whole suite without a single
failing check "survived" - a blind spot in the validation.

  scripts/mutation_test.py [--only id1,id2]
"""
import argparse
import json
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "build" / "mutants"


def sh(cmd, log):
    with open(log, "w") as f:
        return subprocess.run(cmd, cwd=ROOT, shell=True, stdout=f, stderr=subprocess.STDOUT).returncode


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--only", default="")
    a = ap.parse_args()
    muts = json.loads((ROOT / "bugs" / "mutations.json").read_text())
    if a.only:
        muts = [m for m in muts if m["id"] in a.only.split(",")]
    kver = (ROOT / "build" / "kernel" / "version").read_text().strip()
    kdir = ROOT / "build" / "kernel" / "root" / "usr" / "src" / f"linux-headers-{kver}"
    OUT.mkdir(parents=True, exist_ok=True)
    busybox = shutil.which("busybox")

    results = []
    for m in muts:
        t0 = time.time()
        work = OUT / m["id"]
        shutil.rmtree(work, ignore_errors=True)
        shutil.copytree(ROOT / "driver", work / "driver",
                        ignore=shutil.ignore_patterns("*.o", "*.ko", "*.mod*", ".*.cmd", "Module.symvers", "modules.order"))
        src = (work / "driver" / "edu_pci.c").read_text()
        assert src.count(m["find"]) == 1, m["id"]
        (work / "driver" / "edu_pci.c").write_text(src.replace(m["find"], m["replace"]))
        r = {**m}
        if sh(f"make -C {work}/driver KDIR={kdir}", work / "build.log"):
            r.update(status="COMPILE_FAIL", caught_by="-", detail="mutant did not compile")
        else:
            sh(f"python3 scripts/mkinitramfs.py {work}/initramfs.cpio.gz --init guest/init "
               f"--file /bin/busybox={busybox} --file /bin/edu_diag=build/edu_diag "
               f"--file /lib/edu_pci.ko={work}/driver/edu_pci.ko", work / "initramfs.log")
            rc = sh(f"python3 scripts/run_vm.py --kernel build/kernel/vmlinuz --initrd {work}/initramfs.cpio.gz "
                    f"--seed 11 --cycles 4 --timeout 600 --stop-on-fail --log {work}/serial.log", work / "vm.log")
            text = (work / "vm.log").read_text(errors="replace")
            fail = re.search(r"\[FAIL\] (\S+)\s+(\S+)\s+(.*)", text)
            probs = re.findall(r"PROBLEM (.*)", text)
            prob = next((p for p in probs if p.startswith(("kernel oops", "emulator aborted"))), None) \
                or (probs[0] if probs else None)
            if rc == 0:
                r.update(status="SURVIVED", caught_by="-", detail="every check passed")
            elif fail:
                r.update(status="KILLED", caught_by=fail.group(1), detail=fail.group(3).strip()[:150])
            else:
                r.update(status="KILLED", caught_by="run supervisor", detail=(prob or "VM failed")[:150])
        r["secs"] = round(time.time() - t0)
        print(f"[{r['status']:>8}] {m['id']:<26} {r['caught_by']:<26} {r['detail'][:80]}", flush=True)
        results.append(r)

    prev = OUT / "report.json"                    # --only re-runs merge into the last full report
    if a.only and prev.exists():
        merged = {r["id"]: r for r in json.loads(prev.read_text())}
        merged.update({r["id"]: r for r in results})
        order = [x["id"] for x in json.loads((ROOT / "bugs" / "mutations.json").read_text())]
        results = [merged[i] for i in order if i in merged]

    killed = sum(r["status"] == "KILLED" for r in results)
    lines = [f"# Driver mutation testing: {killed}/{len(results)} injected bugs detected\n",
             "| Injected bug | Caught by | First failure |", "|---|---|---|"]
    for r in results:
        lines.append(f"| **`{r['id']}`**<br><sub>{r['desc']}</sub> | `{r['caught_by']}` | <sub>{r['detail'].replace('|', '/')}</sub> |")
    (OUT / "report.md").write_text("\n".join(lines) + "\n")
    (OUT / "report.json").write_text(json.dumps(results, indent=2))
    print("\n".join(lines))
    return 0 if killed == len(results) else 1


if __name__ == "__main__":
    sys.exit(main())
