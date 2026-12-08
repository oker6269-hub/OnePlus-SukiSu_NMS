#!/usr/bin/env python3
"""Integrate the opt-in KRILIKD exec gate as a self-contained built-in driver.

The C source lives in this repository (.github/kernel-src/krilikd_exec_gate/)
and is copied into drivers/misc/; the Kconfig entry and the Makefile object are
inserted programmatically at stable end-of-file anchors, so one integration
serves android14-6.1, android15-6.6 and android16-6.12 without per-sublevel
context patches.

Every precondition (family/version match, anchors, the tracepoint and
task_work APIs the driver relies on) is checked before any file is written.
Re-running on a tree that already carries exactly this integration is a no-op;
a partial or different integration is refused. The provenance JSON is written
in every case; it contains source/patch identity only, never device
identifiers or credentials.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import subprocess
import sys
from pathlib import Path

FAMILIES = {
    "android13-5.15": (5, 15),
    "android14-6.1": (6, 1),
    "android15-6.6": (6, 6),
    "android16-6.12": (6, 12),
}
SYMBOL = "KRILIKD_EXEC_GATE"
OBJECT = "krilikd_exec_gate.o"
SOURCE_NAME = "krilikd_exec_gate.c"
TARGET = "drivers/misc/" + SOURCE_NAME
KCONFIG = "drivers/misc/Kconfig"
MAKEFILE = "drivers/misc/Makefile"
MAKEFILE_LINE = "obj-$(CONFIG_KRILIKD_EXEC_GATE)\t+= krilikd_exec_gate.o"
KCONFIG_BLOCK = (
    "config KRILIKD_EXEC_GATE\n"
    '\tbool "KRILIKD exec gate for a root Zygisk monitor (fail-safe, opt-in)"\n'
    "\tdepends on TRACEPOINTS\n"
    "\tdefault n\n"
    "\thelp\n"
    "\t  Adds /dev/krilikd_exec_gate (root, CAP_SYS_ADMIN, single opener).\n"
    "\t  A connected monitor may register up to 8 exact executable paths\n"
    "\t  and arm the gate; a task that execs one of them is then held\n"
    "\t  before returning to user space until the monitor releases it,\n"
    "\t  for at most 3000 ms. Closing the device disarms the gate and\n"
    "\t  releases every held task. More than 5 counted gated execs\n"
    "\t  within 60 s switch the gate off for the rest of the boot; an\n"
    "\t  exec counts when init started it (a Zygote restart) or when it\n"
    "\t  was not released in time. Nothing is gated while no monitor is\n"
    "\t  connected.\n"
    "\n"
    "\t  If unsure, say N.\n"
    "\n"
)
# API assumptions of the driver, checked against the actual tree.
API_ANCHORS = (
    ("include/trace/events/sched.h", "TRACE_EVENT(sched_process_exec,"),
    ("include/trace/events/sched.h", "TP_PROTO(struct task_struct *p, pid_t old_pid,\n\t\t struct linux_binprm *bprm),"),
    ("include/linux/task_work.h", "TWA_RESUME,"),
    ("include/linux/task_work.h", "int task_work_add(struct task_struct *task, struct callback_head *twork,"),
    ("include/linux/miscdevice.h", "int misc_register(struct miscdevice *misc);"),
    ("include/linux/binfmts.h", "const char *filename;"),
)


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def version(tree: Path) -> tuple[int, int, int]:
    values: dict[str, int] = {}
    for line in (tree / "Makefile").read_text(encoding="utf-8").splitlines():
        match = re.fullmatch(r"(VERSION|PATCHLEVEL|SUBLEVEL) = (\d+)", line)
        if match:
            values.setdefault(match.group(1), int(match.group(2)))
    if set(values) != {"VERSION", "PATCHLEVEL", "SUBLEVEL"}:
        raise ValueError("Makefile lacks exact numeric VERSION/PATCHLEVEL/SUBLEVEL")
    return values["VERSION"], values["PATCHLEVEL"], values["SUBLEVEL"]


def git_head(tree: Path) -> str:
    try:
        result = subprocess.run(["git", "-C", str(tree), "rev-parse", "HEAD"],
                                text=True, capture_output=True, check=False)
    except OSError:
        return "unknown"
    commit = result.stdout.strip()
    return commit if result.returncode == 0 and re.fullmatch(r"[0-9a-f]{40}", commit) else "unknown"


def kconfig_state(text: str) -> str:
    """Return 'absent' or 'present'; raise on any unexpected layout."""
    count = len(re.findall(rf"^config {SYMBOL}$", text, flags=re.M))
    if count == 0:
        if not text.rstrip("\n").endswith("\nendmenu"):
            raise ValueError(f"{KCONFIG}: final 'endmenu' anchor changed")
        if text.count('menu "Misc devices"') != 1:
            raise ValueError(f"{KCONFIG}: expected exactly one 'Misc devices' menu")
        return "absent"
    if count == 1 and text.count(KCONFIG_BLOCK) == 1:
        return "present"
    raise ValueError(f"{KCONFIG}: a different or duplicate {SYMBOL} entry exists; refusing")


def makefile_state(text: str) -> str:
    lines = text.splitlines()
    mentions = [line for line in lines if "KRILIKD_EXEC_GATE" in line or OBJECT in line]
    if not mentions:
        return "absent"
    if mentions == [MAKEFILE_LINE]:
        return "present"
    raise ValueError(f"{MAKEFILE}: a different or duplicate exec gate object line exists; refusing")


def insert_kconfig(text: str) -> str:
    body = text.rstrip("\n")
    prefix = body[: -len("endmenu")]
    if not prefix.endswith("\n\n"):
        prefix += "\n"
    return prefix + KCONFIG_BLOCK + "endmenu\n"


def insert_makefile(text: str) -> str:
    if text and not text.endswith("\n"):
        text += "\n"
    return text + MAKEFILE_LINE + "\n"


def apply(args: argparse.Namespace) -> dict:
    tree = Path(args.tree).resolve()
    source = Path(args.source).resolve()
    output = Path(args.output).resolve()
    report: dict = {
        "schema": 1,
        "feature": "krilikd_exec_gate",
        "config": "CONFIG_" + SYMBOL,
        "family": args.family,
        "status": "preflight_failed",
        "source_commit": git_head(tree),
        "scope": "source integration and static checks only; not boot, KriZygisk or runtime validation",
    }
    try:
        if args.family not in FAMILIES:
            raise ValueError("exec gate is reviewed only for " + ", ".join(sorted(FAMILIES)))
        major, patchlevel, sublevel = version(tree)
        report["kernel"] = f"{major}.{patchlevel}.{sublevel}"
        if (major, patchlevel) != FAMILIES[args.family]:
            raise ValueError(f"tree is {major}.{patchlevel}.{sublevel}, not {args.family}")
        payload = source.read_bytes()
        report.update({"source": SOURCE_NAME, "source_sha256": sha256_bytes(payload)})
        for marker in ("register_trace_sched_process_exec(kxg_probe, NULL)",
                       "task_work_add(p, &rec->work, TWA_RESUME)",
                       "late_initcall(kxg_init);"):
            if marker not in payload.decode("utf-8"):
                raise ValueError(f"exec gate source lacks expected marker: {marker}")
        if re.search(r"\bEXPORT_SYMBOL\w*\s*\(", payload.decode("utf-8")):
            raise ValueError("exec gate source must not export symbols (KMI)")

        for relative, anchor in API_ANCHORS:
            path = tree / relative
            if not path.is_file() or anchor not in path.read_text(encoding="utf-8", errors="replace"):
                raise ValueError(f"API anchor missing in {relative}: {anchor!r}")
        drivers_makefile = (tree / "drivers/Makefile").read_text(encoding="utf-8")
        if not re.search(r"^obj-y\s*\+=.*\bmisc/", drivers_makefile, flags=re.M):
            raise ValueError("drivers/Makefile does not build drivers/misc/ unconditionally")

        kconfig_path, makefile_path, target = tree / KCONFIG, tree / MAKEFILE, tree / TARGET
        kconfig_text = kconfig_path.read_text(encoding="utf-8")
        makefile_text = makefile_path.read_text(encoding="utf-8")
        states = {
            "kconfig": kconfig_state(kconfig_text),
            "makefile": makefile_state(makefile_text),
            "source": "absent" if not target.exists() else (
                "present" if target.is_file() and target.read_bytes() == payload else "different"),
        }
        if states["source"] == "different":
            raise ValueError(f"{TARGET} exists with different content; refusing")
        if set(states.values()) == {"present"}:
            report["status"] = "already_applied"
        elif set(states.values()) == {"absent"}:
            target.write_bytes(payload)
            kconfig_path.write_text(insert_kconfig(kconfig_text), encoding="utf-8")
            makefile_path.write_text(insert_makefile(makefile_text), encoding="utf-8")
            report["status"] = "applied"
        else:
            raise ValueError("partial exec gate integration found " + json.dumps(states, sort_keys=True)
                             + "; refusing")

        kconfig_text = kconfig_path.read_text(encoding="utf-8")
        if kconfig_state(kconfig_text) != "present" or not kconfig_text.rstrip("\n").endswith("\nendmenu"):
            raise ValueError("Kconfig verification failed after integration")
        if makefile_path.read_text(encoding="utf-8").splitlines().count(MAKEFILE_LINE) != 1:
            raise ValueError("expected exactly one exec gate Makefile object")
        if target.read_bytes() != payload:
            raise ValueError("integrated source differs from the repository copy")
        report["files"] = [TARGET, KCONFIG, MAKEFILE]
        report["exports_added"] = 0
        return report
    except (OSError, UnicodeDecodeError, ValueError) as exc:
        if report["status"] in ("applied", "already_applied"):
            report["status"] = "verify_failed"
        report["error"] = str(exc)
        raise ValueError(str(exc)) from exc
    finally:
        output.parent.mkdir(parents=True, exist_ok=True)
        output.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--tree", required=True)
    parser.add_argument("--family", required=True)
    parser.add_argument("--source", required=True)
    parser.add_argument("--output", required=True)
    args = parser.parse_args()
    try:
        report = apply(args)
    except ValueError as exc:
        print(f"KRILIKD exec gate preflight error: {exc}", file=sys.stderr)
        return 1
    print(f"KRILIKD exec gate: {report['kernel']}, {report['status']}, "
          f"{SOURCE_NAME} SHA-256 {report['source_sha256']}, no exported symbols")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
