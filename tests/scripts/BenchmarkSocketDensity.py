#!/usr/bin/env python3
#
# Copyright(c) 2026 Intel Corporation
# SPDX - License - Identifier: BSD - 2 - Clause - Patent
#
"""Socket-level single-stream and multi-stream real-time FPS density benchmark for SVT-JPEG-XS.

Runs a single user-specified codec configuration (format, bit depth, resolution, BPP / lossless,
encode and/or decode) at --lp N (default 1):
  1. Measures 1-stream baseline FPS.
  2. Searches concurrent stream count on one CPU socket until --target-fps (default 60) breaks,
     reporting the exact maximum number of concurrent streams sustaining >= target FPS.

Works both locally (e.g. single-socket GNRD) and on multi-socket servers such as
Dell PowerEdge R770 (Intel Xeon 6767P, 64C/128T per socket, any SNC mode).
"""

import argparse
import contextlib
import csv
import datetime
import fcntl
import math
import os
import re
import shlex
import shutil
import signal
import socket
import stat
import statistics
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass
from pathlib import Path
from typing import IO, Dict, Iterator, List, Optional, Tuple

RESOLUTIONS: Dict[str, Tuple[int, int]] = {
    "1080p": (1920, 1080),
    "2160p": (3840, 2160),
}

DEFAULT_DEPTH_BY_FMT: Dict[str, int] = {
    "yuv422": 10,
    "yuv420": 10,
    "v210": 10,
    "yuva422": 8,
    "rgba": 8,
    "rgb": 8,
    "yuv444": 8,
    "yuva444": 8,
}


# ---------------------------------------------------------------------------
# Topology & system helpers
# ---------------------------------------------------------------------------
def expand_cpulist(spec: str) -> List[int]:
    cpus: List[int] = []
    spec = spec.strip()
    if not spec:
        return cpus
    for part in spec.split(","):
        part = part.strip()
        if not part:
            continue
        if "-" in part:
            lo, hi = part.split("-", 1)
            cpus.extend(range(int(lo), int(hi) + 1))
        else:
            cpus.append(int(part))
    return sorted(set(cpus))


def format_cpulist(cpus: List[int]) -> str:
    return ",".join(str(c) for c in cpus)


@dataclass
class SocketTopology:
    socket_id: int
    phys_cpus: List[int]  # 1st SMT sibling per physical core
    all_cpus: List[int]  # phys_cpus followed by 2nd+ SMT siblings
    core_groups: List[List[int]]  # per physical core: [primary_cpu, smt_sibling, ...]
    numa_nodes: List[int]  # NUMA memory nodes belonging to this socket
    cpu_to_node: Dict[
        int, int
    ]  # CPU -> local NUMA node (for SNC-aware per-core/cpu pinning)
    cpu_model: str
    total_sockets: int


def detect_socket_topology(requested_socket: Optional[int]) -> SocketTopology:
    allowed_cpus: Optional[set] = None
    allowed_mems: Optional[set] = None
    with open("/proc/self/status", "r", encoding="utf-8") as f:
        for line in f:
            if line.startswith("Cpus_allowed_list:"):
                allowed_cpus = set(expand_cpulist(line.split(":", 1)[1]))
            elif line.startswith("Mems_allowed_list:"):
                allowed_mems = set(expand_cpulist(line.split(":", 1)[1]))

    cpu_model = "Unknown"
    try:
        with open("/proc/cpuinfo", "r", encoding="utf-8") as f:
            for line in f:
                if line.startswith("model name"):
                    cpu_model = line.split(":", 1)[1].strip()
                    break
    except OSError:
        pass

    cpu_to_node: Dict[int, int] = {}
    node_root = Path("/sys/devices/system/node")
    if node_root.is_dir():
        for entry in sorted(node_root.glob("node[0-9]*")):
            m = re.match(r"node(\d+)$", entry.name)
            if not m:
                continue
            nid = int(m.group(1))
            cpulist_path = entry / "cpulist"
            if cpulist_path.is_file():
                for c in expand_cpulist(cpulist_path.read_text(encoding="utf-8")):
                    cpu_to_node[c] = nid

    socket_core_groups: Dict[int, Dict[int, List[int]]] = {}
    socket_nodes: Dict[int, set] = {}

    cpu_root = Path("/sys/devices/system/cpu")
    cpu_ids = []
    for entry in cpu_root.glob("cpu[0-9]*"):
        m = re.match(r"cpu(\d+)$", entry.name)
        if m:
            cpu_ids.append(int(m.group(1)))
    cpu_ids.sort()

    for cpu in cpu_ids:
        if allowed_cpus is not None and cpu not in allowed_cpus:
            continue
        online_path = cpu_root / f"cpu{cpu}/online"
        if (
            online_path.is_file()
            and online_path.read_text(encoding="utf-8").strip() == "0"
        ):
            continue
        topo_dir = cpu_root / f"cpu{cpu}/topology"
        pkg_path = topo_dir / "physical_package_id"
        sib_path = topo_dir / "thread_siblings_list"
        if not pkg_path.is_file() or not sib_path.is_file():
            continue
        pkg = int(pkg_path.read_text(encoding="utf-8").strip())
        siblings = expand_cpulist(sib_path.read_text(encoding="utf-8"))
        core_key = siblings[0] if siblings else cpu
        socket_core_groups.setdefault(pkg, {})
        socket_nodes.setdefault(pkg, set())
        socket_core_groups[pkg].setdefault(core_key, []).append(cpu)
        nid = cpu_to_node.get(cpu, 0)
        if allowed_mems is None or nid in allowed_mems:
            socket_nodes[pkg].add(nid)

    if not socket_core_groups:
        raise RuntimeError(
            "Could not detect any online allowed CPUs in /sys/devices/system/cpu"
        )

    avail_sockets = sorted(socket_core_groups.keys())
    if requested_socket is not None:
        if requested_socket not in socket_core_groups:
            raise RuntimeError(
                f"Requested socket {requested_socket} not available (found sockets: {avail_sockets})"
            )
        sock = requested_socket
    else:
        sock = avail_sockets[0]

    core_groups = sorted(
        (sorted(grp) for grp in socket_core_groups[sock].values() if grp),
        key=lambda grp: grp[0],
    )
    if not core_groups:
        raise RuntimeError(f"No online allowed CPUs found on socket {sock}")
    phys = [grp[0] for grp in core_groups]
    smt = [c for grp in core_groups for c in grp[1:]]
    nodes = sorted(socket_nodes[sock]) if socket_nodes[sock] else [0]
    return SocketTopology(
        socket_id=sock,
        phys_cpus=phys,
        all_cpus=phys + smt,
        core_groups=core_groups,
        numa_nodes=nodes,
        cpu_to_node=cpu_to_node,
        cpu_model=cpu_model,
        total_sockets=len(avail_sockets),
    )


def get_available_ram_gb() -> float:
    try:
        with open("/proc/meminfo", "r", encoding="utf-8") as f:
            for line in f:
                if line.startswith("MemAvailable:"):
                    kb = int(line.split()[1])
                    return kb / (1024.0 * 1024.0)
    except OSError:
        pass
    return 64.0


def get_numa_node_avail_ram_gb(node_id: int) -> Optional[float]:
    meminfo = Path(f"/sys/devices/system/node/node{node_id}/meminfo")
    if not meminfo.is_file():
        return None
    fields: Dict[str, int] = {}
    try:
        for line in meminfo.read_text(encoding="utf-8").splitlines():
            # Format: "Node 0 MemFree:        338346008 kB"
            parts = line.split()
            if len(parts) >= 4 and parts[0] == "Node":
                key = parts[2].rstrip(":")
                fields[key] = int(parts[3])
    except (OSError, ValueError):
        return None
    if "MemFree" not in fields:
        return None
    reclaimable = (
        fields.get("Inactive(file)", 0)
        + fields.get("Active(file)", 0)
        + fields.get("SReclaimable", 0)
    )
    if reclaimable == 0 and "FilePages" in fields:
        reclaimable = fields["FilePages"]
    return (fields["MemFree"] + reclaimable) / (1024.0 * 1024.0)


def get_bound_avail_ram_gb(topo: SocketTopology, pin_mode: str) -> float:
    """Return available RAM (GiB) budgeted against the NUMA node(s) streams bind to."""
    host_avail = get_available_ram_gb()
    node_avails: Dict[int, float] = {}
    for nid in topo.numa_nodes:
        val = get_numa_node_avail_ram_gb(nid)
        if val is not None:
            node_avails[nid] = val
    if not node_avails:
        return host_avail
    socket_avail = min(host_avail, sum(node_avails.values()))
    if pin_mode in ("core", "cpu") and len(node_avails) > 1:
        # In core/cpu mode each stream binds to one local SNC node; bound total
        # capacity by the tightest node so no individual node hits OOM.
        return min(socket_avail, min(node_avails.values()) * len(node_avails))
    return socket_avail


def get_git_commit(repo_root: Path) -> str:
    try:
        out = subprocess.check_output(
            ["git", "-C", str(repo_root), "rev-parse", "--short", "HEAD"],
            stderr=subprocess.DEVNULL,
            text=True,
        ).strip()
        dirty = subprocess.call(
            ["git", "-C", str(repo_root), "diff", "--quiet"],
            stderr=subprocess.DEVNULL,
        )
        return f"{out}{'-dirty' if dirty else ''}"
    except Exception:
        return "unknown"


def has_passwordless_sudo() -> bool:
    if shutil.which("sudo") is None:
        return False
    try:
        return (
            subprocess.call(
                ["sudo", "-n", "true"],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            == 0
        )
    except OSError:
        return False


# ---------------------------------------------------------------------------
# Governor & ramdisk resource manager
# ---------------------------------------------------------------------------
GOV_SYSFS_RE = re.compile(
    r"^/sys/devices/system/cpu/cpu[0-9]+/cpufreq/scaling_governor$"
)


@contextlib.contextmanager
def _defer_signals() -> Iterator[None]:
    """Temporarily block SIGINT/SIGTERM across short ownership/cleanup transitions."""
    if not hasattr(signal, "pthread_sigmask"):
        yield
        return
    sigs = {signal.SIGINT, signal.SIGTERM}
    old_mask = signal.pthread_sigmask(signal.SIG_BLOCK, sigs)
    try:
        yield
    finally:
        signal.pthread_sigmask(signal.SIG_SETMASK, old_mask)


def _is_governor_sysfs_path(path_str: str) -> bool:
    return GOV_SYSFS_RE.match(path_str) is not None


def _governor_holder_starttime(pid: int) -> Optional[str]:
    try:
        stat_line = Path(f"/proc/{pid}/stat").read_text(encoding="utf-8")
        idx = stat_line.rindex(") ")
        fields = stat_line[idx + 2 :].split()
        # /proc/<pid>/stat field 22 (starttime) is index 19 after ") " (field 3 is index 0)
        return fields[19] if len(fields) > 19 else None
    except (OSError, ValueError):
        return None


def _governor_holder_identity(pid: int) -> Optional[str]:
    start = _governor_holder_starttime(pid)
    return f"{pid}:{start}" if start else None


def _governor_holder_alive(recorded: str) -> bool:
    parts = recorded.split(":", 1)
    if len(parts) != 2 or not parts[0].isdigit() or not parts[1]:
        return False
    start_now = _governor_holder_starttime(int(parts[0]))
    return start_now is not None and start_now == parts[1]


def _atomic_write_text(target: Path, content: str) -> None:
    tmp = target.parent / f"{target.name}.tmp.{os.getpid()}"
    try:
        with open(tmp, "w", encoding="utf-8") as f:
            f.write(content)
            f.flush()
        os.replace(tmp, target)
    except BaseException:
        try:
            tmp.unlink()
        except OSError:
            pass
        raise


def _run_sudo_tee(path_str: str, value: str) -> int:
    """Write a single line via `sudo -n tee` and ensure the child is reaped on abort."""
    p = subprocess.Popen(
        ["sudo", "-n", "tee", path_str],
        stdin=subprocess.PIPE,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        text=True,
    )
    try:
        p.communicate(input=f"{value}\n")
        return p.returncode
    except BaseException:
        with _defer_signals():
            if p.stdin is not None and not p.stdin.closed:
                try:
                    p.stdin.close()
                except OSError:
                    pass
            if p.poll() is None:
                try:
                    p.terminate()
                except OSError:
                    # setuid sudo cannot be signaled by non-root; wait for it to finish
                    pass
                p.wait()
        raise


class RunEnvironment:
    """Manages CPU governor pinning (compatible with tests/scripts/perf_governor.sh)
    and socket-local tmpfs ramdisk lifecycle."""

    def __init__(
        self,
        topo: SocketTopology,
        use_governor: bool,
        tmp_dir_override: Optional[str],
        ramdisk_size_gb: int,
        gov_lock_dir: Optional[Path] = None,
    ) -> None:
        self.topo = topo
        self.use_governor = use_governor
        self.tmp_dir_override = tmp_dir_override
        self.ramdisk_size_gb = ramdisk_size_gb
        self.sudo_ok = (
            has_passwordless_sudo()
            if (self.use_governor or not self.tmp_dir_override)
            else False
        )
        self.gov_lock_dir = gov_lock_dir or Path(
            f"/tmp/.svt_jpegxs_perf_governor-{os.getuid()}"
        )
        self.gov_lock_file = self.gov_lock_dir / "lock"
        self.gov_holders_file = self.gov_lock_dir / "holders"
        self.gov_save_file = self.gov_lock_dir / "saved"
        self.gov_acquired = False
        self.gov_self_id: Optional[str] = None
        self.ramdisk_mount: Optional[Path] = None
        self.work_dir: Optional[Path] = None
        self.cleaned = False

    def setup(self) -> Path:
        if self.use_governor:
            self._acquire_governor()
        self._setup_workdir()
        assert self.work_dir is not None
        return self.work_dir

    def _prune_dead_holders(self, self_id: str) -> List[str]:
        if not self.gov_holders_file.is_file():
            return []
        live: List[str] = []
        try:
            for raw in self.gov_holders_file.read_text(encoding="utf-8").splitlines():
                line = raw.strip()
                if not line or line == self_id:
                    continue
                if _governor_holder_alive(line):
                    live.append(line)
        except OSError:
            pass
        return live

    def _unwind_governor_save(self) -> bool:
        """Restore governors from gov_save_file and remove it only if all restores succeed."""
        if not self.gov_save_file.is_file():
            return True
        try:
            lines = self.gov_save_file.read_text(encoding="utf-8").splitlines()
        except OSError as exc:
            print(
                f"WARN: failed to read {self.gov_save_file} ({exc}); retaining recovery file",
                file=sys.stderr,
            )
            return False
        all_ok = True
        for raw in lines:
            parts = raw.split(None, 1)
            if len(parts) != 2:
                continue
            rf, rg = parts[0], parts[1].strip()
            if not _is_governor_sysfs_path(rf) or not rg:
                continue
            try:
                rc = _run_sudo_tee(rf, rg)
                if rc != 0:
                    all_ok = False
                    print(
                        f"WARN: failed to restore {rf} back to '{rg}'",
                        file=sys.stderr,
                    )
            except OSError:
                all_ok = False
                print(
                    f"WARN: failed to restore {rf} back to '{rg}'",
                    file=sys.stderr,
                )
        if all_ok:
            try:
                self.gov_save_file.unlink()
            except OSError:
                pass
        else:
            print(
                f"WARN: retaining {self.gov_save_file} because one or more governor restores failed",
                file=sys.stderr,
            )
        return all_ok

    def _write_holders_with_retry(self, holders: List[str]) -> bool:
        content = ("\n".join(holders) + "\n") if holders else ""
        for _ in range(3):
            try:
                _atomic_write_text(self.gov_holders_file, content)
                return True
            except OSError:
                time.sleep(0.2)
        return False

    def _verify_gov_lock_dir(self) -> bool:
        try:
            os.makedirs(self.gov_lock_dir, mode=0o700, exist_ok=True)
        except OSError:
            pass
        flags = (
            os.O_RDONLY | getattr(os, "O_DIRECTORY", 0) | getattr(os, "O_NOFOLLOW", 0)
        )
        try:
            fd = os.open(self.gov_lock_dir, flags)
        except OSError:
            return False
        try:
            st = os.fstat(fd)
            if not stat.S_ISDIR(st.st_mode) or st.st_uid != os.getuid():
                return False
            if stat.S_IMODE(st.st_mode) != 0o700:
                try:
                    os.fchmod(fd, 0o700)
                except OSError:
                    return False
                st = os.fstat(fd)
            return stat.S_IMODE(st.st_mode) == 0o700
        finally:
            os.close(fd)

    def _acquire_governor(self) -> None:
        gov_files = sorted(
            Path("/sys/devices/system/cpu").glob("cpu[0-9]*/cpufreq/scaling_governor")
        )
        if not gov_files:
            print(
                "INFO: no cpufreq scaling_governor sysfs found - skipping governor pinning"
            )
            return
        avail_path = Path(
            "/sys/devices/system/cpu/cpu0/cpufreq/scaling_available_governors"
        )
        if (
            not avail_path.is_file()
            or "performance" not in avail_path.read_text(encoding="utf-8").split()
        ):
            print("INFO: 'performance' governor not available - leaving governor as-is")
            return
        if not self.sudo_ok:
            print(
                "WARN: passwordless sudo unavailable - cannot pin CPU governor to 'performance'"
            )
            return
        if not self._verify_gov_lock_dir():
            print(
                f"WARN: {self.gov_lock_dir} is not a private directory owned by this user - skipping governor pinning",
                file=sys.stderr,
            )
            return
        self_id = _governor_holder_identity(os.getpid())
        if not self_id:
            print(
                "WARN: could not determine process identity - skipping governor pinning",
                file=sys.stderr,
            )
            return
        self.gov_self_id = self_id

        with open(self.gov_lock_file, "a+", encoding="utf-8") as lock_fh:
            fcntl.flock(lock_fh.fileno(), fcntl.LOCK_EX)
            try:
                live_holders = self._prune_dead_holders(self_id)
                was_first_holder = False

                if not live_holders:
                    # Capture original governors into gov_save_file atomically before
                    # modifying any CPU, unless a leftover save file from a killed
                    # holder already preserves the true original values.
                    if not self.gov_save_file.is_file():
                        saved: List[Tuple[str, str]] = []
                        for gf in gov_files:
                            try:
                                orig = gf.read_text(encoding="utf-8").strip()
                            except OSError:
                                print(
                                    f"WARN: failed to read {gf} while capturing original governors - skipping pinning",
                                    file=sys.stderr,
                                )
                                return
                            if not orig:
                                print(
                                    f"WARN: {gf} read as empty while capturing original governors - skipping pinning",
                                    file=sys.stderr,
                                )
                                return
                            saved.append((str(gf), orig))
                        if all(orig == "performance" for _, orig in saved):
                            print(
                                "INFO: CPU governor is already 'performance' on all cores"
                            )
                            return
                        save_text = "".join(f"{p} {g}\n" for p, g in saved)
                        with _defer_signals():
                            _atomic_write_text(self.gov_save_file, save_text)

                    was_first_holder = True
                    try:
                        pin_failed = False
                        for gf in gov_files:
                            rc = _run_sudo_tee(str(gf), "performance")
                            if rc != 0:
                                pin_failed = True
                                break
                        if pin_failed:
                            print(
                                "WARN: failed to pin CPU governor - restoring partial changes",
                                file=sys.stderr,
                            )
                            with _defer_signals():
                                self._unwind_governor_save()
                            return
                        with _defer_signals():
                            if not self._write_holders_with_retry(
                                live_holders + [self_id]
                            ):
                                print(
                                    "WARN: failed to record governor holder - skipping pinning",
                                    file=sys.stderr,
                                )
                                self._unwind_governor_save()
                                return
                            self.gov_acquired = True
                    except BaseException:
                        with _defer_signals():
                            if not self.gov_acquired:
                                self._unwind_governor_save()
                        raise
                else:
                    with _defer_signals():
                        if not self._write_holders_with_retry(live_holders + [self_id]):
                            print(
                                "WARN: failed to record governor holder - skipping pinning",
                                file=sys.stderr,
                            )
                            return
                        self.gov_acquired = True

                if was_first_holder:
                    print(
                        f"INFO: CPU governor pinned to 'performance' ({len(gov_files)} CPUs; first live holder)"
                    )
                else:
                    print(
                        f"INFO: joined active 'performance' governor session ({len(live_holders) + 1} live holders)"
                    )
            finally:
                fcntl.flock(lock_fh.fileno(), fcntl.LOCK_UN)

    def _restore_governor(self) -> None:
        if not self.gov_acquired:
            return
        self.gov_acquired = False
        self_id = (
            self.gov_self_id
            or _governor_holder_identity(os.getpid())
            or f"{os.getpid()}:0"
        )
        if not self._verify_gov_lock_dir():
            return
        try:
            with open(self.gov_lock_file, "a+", encoding="utf-8") as lock_fh:
                fcntl.flock(lock_fh.fileno(), fcntl.LOCK_EX)
                try:
                    live_holders = self._prune_dead_holders(self_id)
                    if not live_holders:
                        if self.gov_save_file.is_file():
                            if self._unwind_governor_save():
                                print(
                                    "INFO: CPU governor restored to original state (last live holder)"
                                )
                        try:
                            self.gov_holders_file.unlink()
                        except OSError:
                            pass
                    else:
                        self._write_holders_with_retry(live_holders)
                finally:
                    fcntl.flock(lock_fh.fileno(), fcntl.LOCK_UN)
        except OSError as exc:
            print(f"WARN: failed to release governor lock: {exc}", file=sys.stderr)

    def _unmount_ramdisk(self) -> None:
        if self.ramdisk_mount is None:
            return
        mount_pt = self.ramdisk_mount
        rc = subprocess.call(
            ["sudo", "-n", "umount", str(mount_pt)],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        if rc != 0:
            subprocess.call(
                ["sudo", "-n", "umount", "-l", str(mount_pt)],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
        subprocess.call(
            ["sudo", "-n", "rmdir", str(mount_pt)],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        self.ramdisk_mount = None

    def _setup_workdir(self) -> None:
        if self.tmp_dir_override:
            p = Path(self.tmp_dir_override)
            p.mkdir(parents=True, exist_ok=True)
            self.work_dir = Path(tempfile.mkdtemp(prefix="svt_density_", dir=str(p)))
            print(f"INFO: using scratch directory {self.work_dir}")
            return

        if self.sudo_ok:
            mount_pt = Path(f"/mnt/svt_jpegxs_density_ramdisk_{os.getpid()}")
            nodes_str = ",".join(str(n) for n in self.topo.numa_nodes)
            with _defer_signals():
                # Register ownership before creating/mounting so cleanup always tracks it.
                self.ramdisk_mount = mount_pt
                try:
                    subprocess.check_call(["sudo", "-n", "mkdir", "-p", str(mount_pt)])
                    subprocess.check_call(
                        [
                            "sudo",
                            "-n",
                            "mount",
                            "-t",
                            "tmpfs",
                            "-o",
                            f"size={self.ramdisk_size_gb}G,mode=1777,mpol=bind:{nodes_str}",
                            "tmpfs",
                            str(mount_pt),
                        ]
                    )
                    self.work_dir = Path(
                        tempfile.mkdtemp(prefix="svt_density_", dir=str(mount_pt))
                    )
                except (subprocess.CalledProcessError, OSError):
                    self._unmount_ramdisk()
            if self.work_dir is not None:
                print(
                    f"INFO: mounted socket-local tmpfs ({self.ramdisk_size_gb}G, mpol=bind:{nodes_str}) at {mount_pt} (work_dir={self.work_dir})"
                )
                return

        shm = Path("/dev/shm")
        min_shm_bytes = self.ramdisk_size_gb * (1024**3)
        use_shm = False
        if shm.is_dir() and os.access(shm, os.W_OK):
            try:
                use_shm = shutil.disk_usage(shm).free >= min_shm_bytes
            except OSError:
                use_shm = False
        base = shm if use_shm else Path(tempfile.gettempdir())
        self.work_dir = Path(tempfile.mkdtemp(prefix="svt_density_", dir=str(base)))
        print(f"INFO: using scratch directory {self.work_dir} (no sudo tmpfs mount)")

    def cleanup(self) -> None:
        if self.cleaned:
            return
        self.cleaned = True
        with _defer_signals():
            self._restore_governor()
            if self.ramdisk_mount is not None:
                self._unmount_ramdisk()
            elif self.work_dir is not None and self.work_dir.exists():
                shutil.rmtree(self.work_dir, ignore_errors=True)


# ---------------------------------------------------------------------------
# Sample preparation (1080p real/synth + 2160p 2x2 tiled planar/V210)
# ---------------------------------------------------------------------------
def plane_specs(fmt: str, w: int, h: int, bit_depth: int) -> List[Tuple[int, int, int]]:
    bps = 1 if bit_depth <= 8 else 2
    if fmt == "yuv420":
        return [(w, h, bps), (w // 2, h // 2, bps), (w // 2, h // 2, bps)]
    if fmt == "yuv422":
        return [(w, h, bps), (w // 2, h, bps), (w // 2, h, bps)]
    if fmt == "yuva422":
        return [(w, h, bps), (w // 2, h, bps), (w // 2, h, bps), (w, h, bps)]
    if fmt in ("yuv444", "rgb"):
        return [(w, h, bps), (w, h, bps), (w, h, bps)]
    if fmt in ("yuva444", "rgba"):
        return [(w, h, bps), (w, h, bps), (w, h, bps), (w, h, bps)]
    raise ValueError(f"Unsupported planar format for synthesis/tiling: {fmt}")


def tile_planar_2x2(
    src_path: Path,
    dst_path: Path,
    src_w: int,
    src_h: int,
    fmt: str,
    bit_depth: int,
    frames: int,
) -> None:
    """Create a 2x2 tiled (2*src_w x 2*src_h) multi-frame planar YUV/RGB file from a 1080p source."""
    specs = plane_specs(fmt, src_w, src_h, bit_depth)
    with open(src_path, "rb") as fin, open(dst_path, "wb") as fout:
        for _ in range(frames):
            for pw, ph, bps in specs:
                row_bytes = pw * bps
                plane_data = fin.read(row_bytes * ph)
                if len(plane_data) != row_bytes * ph:
                    raise RuntimeError(f"Unexpected EOF while tiling {src_path}")
                tiled_half = bytearray(row_bytes * 2 * ph)
                mv_src = memoryview(plane_data)
                mv_dst = memoryview(tiled_half)
                for y in range(ph):
                    s0 = y * row_bytes
                    s1 = s0 + row_bytes
                    d0 = y * 2 * row_bytes
                    mv_dst[d0 : d0 + row_bytes] = mv_src[s0:s1]
                    mv_dst[d0 + row_bytes : d0 + 2 * row_bytes] = mv_src[s0:s1]
                fout.write(tiled_half)
                fout.write(tiled_half)


def synthesize_1080p_planar(
    fmt: str, bit_depth: int, samples_dir: Path, dst: Path, frames: int = 5
) -> None:
    """Synthesize a 5-frame 1080p planar fixture from touchdown samples when no native sample exists."""
    src_name = (
        "encoder_tests/touchdown_1080p_yuv422p_8_bit_60_frames.yuv"
        if bit_depth <= 8
        else "encoder_tests/touchdown_1080p_yuv422p_10_bit_le_60_frames.yuv"
    )
    src = samples_dir / src_name
    if not src.is_file():
        raise FileNotFoundError(f"Missing sample source: {src}")

    bps = 1 if bit_depth <= 8 else 2
    y_size = 1920 * 1080 * bps
    c_size = (1920 // 2) * 1080 * bps
    frame_size = y_size + 2 * c_size

    with open(src, "rb") as fin, open(dst, "wb") as fout:
        for _ in range(frames):
            frame = fin.read(frame_size)
            if len(frame) != frame_size:
                raise RuntimeError(f"Short read from {src}")
            y_plane = frame[:y_size]
            if fmt == "yuva422":
                fout.write(frame)
                fout.write(y_plane)
            elif fmt in ("rgba", "yuva444"):
                fout.write(y_plane * 4)
            elif fmt in ("rgb", "yuv444"):
                fout.write(y_plane * 3)
            elif fmt == "yuv420":
                # Downsample Cb/Cr vertically 2:1 by taking even rows
                u_plane = frame[y_size : y_size + c_size]
                v_plane = frame[y_size + c_size :]
                row = (1920 // 2) * bps
                fout.write(y_plane)
                for row_idx in range(0, 1080, 2):
                    fout.write(u_plane[row_idx * row : (row_idx + 1) * row])
                for row_idx in range(0, 1080, 2):
                    fout.write(v_plane[row_idx * row : (row_idx + 1) * row])
            else:
                raise ValueError(f"Cannot synthesize 1080p format '{fmt}'")


def synthesize_v210(
    src_422p10: Path,
    dst_v210: Path,
    w: int,
    h: int,
    enc_app: Path,
    dec_app: Path,
    asm_level: str,
    frames: int = 5,
) -> None:
    tmp_jxs = dst_v210.with_suffix(".prep.jxs")
    try:
        subprocess.run(
            [
                str(enc_app),
                "-i",
                str(src_422p10),
                "-w",
                str(w),
                "-h",
                str(h),
                "--input-depth",
                "10",
                "--colour-format",
                "yuv422",
                "--bpp",
                "3",
                "--rc",
                "0",
                "--lossless",
                "1",
                "-n",
                str(frames),
                "--lp",
                "8",
                "--asm",
                asm_level,
                "--no-progress",
                "1",
                "-b",
                str(tmp_jxs),
            ],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )
        subprocess.run(
            [
                str(dec_app),
                "-i",
                str(tmp_jxs),
                "-o",
                str(dst_v210),
                "--output-format",
                "v210",
                "--lp",
                "8",
                "--asm",
                asm_level,
            ],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )
    finally:
        if tmp_jxs.exists():
            tmp_jxs.unlink()


def shift_16bit_le_file(src_path: Path, dst_path: Path, bit_depth: int) -> None:
    """Shift LSB-aligned >8-bit little-endian 16-bit samples to MSB-aligned."""
    shift = 16 - bit_depth
    if shift <= 0:
        if src_path != dst_path:
            shutil.copyfile(src_path, dst_path)
        return
    chunk_size = 1024 * 1024  # 1 MiB (even byte count)
    mask_word = ((1 << bit_depth) - 1).to_bytes(2, "little")
    full_mask = int.from_bytes(mask_word * (chunk_size // 2), "little")
    tmp_dst = dst_path if src_path != dst_path else dst_path.with_suffix(".msb.tmp")
    try:
        with open(src_path, "rb") as fin, open(tmp_dst, "wb") as fout:
            while True:
                chunk = fin.read(chunk_size)
                if not chunk:
                    break
                if len(chunk) % 2 != 0:
                    raise RuntimeError(
                        f"Odd byte length in 16-bit planar fixture {src_path}"
                    )
                if len(chunk) == chunk_size:
                    mask = full_mask
                else:
                    mask = int.from_bytes(mask_word * (len(chunk) // 2), "little")
                shifted = (int.from_bytes(chunk, "little") & mask) << shift
                fout.write(shifted.to_bytes(len(chunk), "little"))
        if tmp_dst != dst_path:
            os.replace(tmp_dst, dst_path)
    except BaseException:
        if tmp_dst != dst_path and tmp_dst.exists():
            try:
                tmp_dst.unlink()
            except OSError:
                pass
        raise


def prepare_input_file(
    fmt: str,
    bit_depth: int,
    w: int,
    h: int,
    custom_input: Optional[str],
    samples_dir: Path,
    work_dir: Path,
    enc_app: Path,
    dec_app: Path,
    asm_level: str,
    msb_aligned: bool = False,
) -> Tuple[Path, bool]:
    """Prepare socket-local input file on ramdisk. Returns (path, is_short_synth)."""
    dst = work_dir / f"input_{w}x{h}_{fmt}_{bit_depth}b.raw"
    if custom_input:
        src = Path(custom_input)
        if not src.is_file():
            raise FileNotFoundError(f"Custom input file not found: {src}")
        min_frame_bytes = estimate_frame_bytes(fmt, w, h, bit_depth)
        src_size = src.stat().st_size
        if src_size < min_frame_bytes:
            raise ValueError(
                f"Custom input file {src} is too small ({src_size} bytes < "
                f"1 frame = {min_frame_bytes} bytes for {w}x{h} {fmt} {bit_depth}-bit)"
            )
        shutil.copyfile(src, dst)
        return dst, False

    if (w, h) not in ((1920, 1080), (3840, 2160)):
        raise ValueError(
            f"Auto-sample preparation supports 1920x1080 and 3840x2160; pass --input for custom resolution {w}x{h}"
        )

    native_1080p = {
        ("yuv422", 10): samples_dir
        / "encoder_tests/touchdown_1080p_yuv422p_10_bit_le_60_frames.yuv",
        ("yuv420", 10): samples_dir
        / "encoder_tests/touchdown_1080p_yuv420p_10_bit_le_60_frames.yuv",
        ("yuv422", 8): samples_dir
        / "encoder_tests/touchdown_1080p_yuv422p_8_bit_60_frames.yuv",
    }

    if fmt == "v210":
        if bit_depth != 10:
            raise ValueError("v210 format requires --bit-depth 10")
        src_422 = native_1080p[("yuv422", 10)]
        if not src_422.is_file():
            raise FileNotFoundError(f"Missing sample source: {src_422}")
        if (w, h) == (1920, 1080):
            print("INFO: synthesizing 5-frame 1080p V210 fixture...")
            synthesize_v210(
                src_422, dst, 1920, 1080, enc_app, dec_app, asm_level, frames=5
            )
        else:
            tiled = work_dir / "tmp_2160p_422p10.yuv"
            try:
                print("INFO: synthesizing 5-frame 2160p V210 fixture (2x2 tiled)...")
                tile_planar_2x2(src_422, tiled, 1920, 1080, "yuv422", 10, frames=5)
                synthesize_v210(
                    tiled, dst, 3840, 2160, enc_app, dec_app, asm_level, frames=5
                )
            finally:
                if tiled.exists():
                    tiled.unlink()
        return dst, True

    # Planar formats
    native = native_1080p.get((fmt, bit_depth))
    is_short_synth = False
    if (w, h) == (1920, 1080):
        if native is not None and native.is_file():
            if msb_aligned and bit_depth > 8:
                print(
                    f"INFO: shifting 1080p {fmt} {bit_depth}-bit fixture to MSB-aligned (<< {16 - bit_depth})..."
                )
                shift_16bit_le_file(native, dst, bit_depth)
                return dst, False
            shutil.copyfile(native, dst)
            return dst, False
        print(f"INFO: synthesizing 5-frame 1080p {fmt} {bit_depth}-bit fixture...")
        synthesize_1080p_planar(fmt, bit_depth, samples_dir, dst, frames=5)
        is_short_synth = True
    elif native is not None and native.is_file():
        print(
            f"INFO: synthesizing 5-frame 2160p {fmt} {bit_depth}-bit fixture (2x2 tiled)..."
        )
        tile_planar_2x2(native, dst, 1920, 1080, fmt, bit_depth, frames=5)
        is_short_synth = True
    else:
        tmp_1080 = work_dir / f"tmp_1080p_{fmt}_{bit_depth}b.yuv"
        try:
            print(
                f"INFO: synthesizing 5-frame 2160p {fmt} {bit_depth}-bit fixture (2x2 tiled)..."
            )
            synthesize_1080p_planar(fmt, bit_depth, samples_dir, tmp_1080, frames=5)
            tile_planar_2x2(tmp_1080, dst, 1920, 1080, fmt, bit_depth, frames=5)
        finally:
            if tmp_1080.exists():
                tmp_1080.unlink()
        is_short_synth = True

    if msb_aligned and bit_depth > 8:
        print(
            f"INFO: shifting {w}x{h} {fmt} {bit_depth}-bit fixture to MSB-aligned (<< {16 - bit_depth})..."
        )
        shift_16bit_le_file(dst, dst, bit_depth)
    return dst, is_short_synth


# ---------------------------------------------------------------------------
# Parallel execution & parsing
# ---------------------------------------------------------------------------
FPS_RE = re.compile(r"average\s+([0-9]+\.[0-9]+)\[fps\]")
LAT_RE = re.compile(
    r"^Latency:\s+min\s+([0-9]+\.[0-9]+)\[ms\],\s+max\s+([0-9]+\.[0-9]+)\[ms\],\s+average\s+([0-9]+\.[0-9]+)\[ms\]",
    re.MULTILINE,
)
EXEC_TIME_RE = re.compile(r"total execution\s+([0-9]+\.[0-9]+)\[s\]")


def read_cpus_stat(cpu_ids: List[int]) -> Tuple[int, int]:
    """Read (busy_ticks, total_ticks) from /proc/stat summed across cpu_ids."""
    wanted = {f"cpu{c}" for c in cpu_ids}
    busy = 0
    total = 0
    try:
        with open("/proc/stat", "r", encoding="utf-8") as f:
            for line in f:
                parts = line.split()
                if not parts or parts[0] not in wanted:
                    continue
                vals = [int(x) for x in parts[1:]]
                # user, nice, system, idle, iowait, irq, softirq, steal
                idle = vals[3] + (vals[4] if len(vals) > 4 else 0)
                t = sum(vals[:8])
                busy += t - idle
                total += t
    except OSError:
        return 0, 0
    return busy, total


MIN_OVERLAP_RATIO = 0.50


@dataclass
class ProbeResult:
    streams: int
    frames_per_stream: int
    wall_sec: float
    errors: int
    min_fps: float
    avg_fps: float
    max_fps: float
    sum_fps: float
    wall_agg_fps: float
    avg_lat_ms: float
    max_lat_ms: float
    cpu_load_pct: float = 0.0
    overlap_ratio: float = 1.0
    peak_rss_gb: float = 0.0

    @property
    def overlap_ok(self) -> bool:
        return self.streams <= 1 or self.overlap_ratio >= MIN_OVERLAP_RATIO

    def passes_target(self, target_fps: float) -> bool:
        return self.errors == 0 and self.overlap_ok and self.min_fps >= target_fps


ACTIVE_PROCS: List[subprocess.Popen] = []


def kill_active_procs() -> None:
    for p in list(ACTIVE_PROCS):
        if p.poll() is None:
            try:
                p.terminate()
            except OSError:
                pass
    time.sleep(0.1)
    for p in list(ACTIVE_PROCS):
        if p.poll() is None:
            try:
                p.kill()
            except OSError:
                pass
    ACTIVE_PROCS.clear()


def build_stream_bindings(
    topo: SocketTopology,
    streams: int,
    pin_mode: str,
    use_smt: bool,
    is_single: bool,
) -> List[Tuple[str, str]]:
    """Return per-stream (physcpubind, membind) pairs for the requested pin_mode."""
    socket_mems = format_cpulist(topo.numa_nodes)
    if pin_mode == "socket":
        if is_single:
            cpus_str = format_cpulist(topo.phys_cpus)
        else:
            cpus_str = format_cpulist(topo.all_cpus if use_smt else topo.phys_cpus)
        return [(cpus_str, socket_mems)] * streams

    bindings: List[Tuple[str, str]] = []
    if pin_mode == "core":
        groups = topo.core_groups
        for i in range(streams):
            grp = groups[i % len(groups)]
            cpus = grp if use_smt else [grp[0]]
            node = topo.cpu_to_node.get(cpus[0], topo.numa_nodes[0])
            mem = str(node) if node in topo.numa_nodes else socket_mems
            bindings.append((format_cpulist(cpus), mem))
        return bindings

    if pin_mode == "cpu":
        pool = topo.all_cpus if use_smt else topo.phys_cpus
        for i in range(streams):
            cpu = pool[i % len(pool)]
            node = topo.cpu_to_node.get(cpu, topo.numa_nodes[0])
            mem = str(node) if node in topo.numa_nodes else socket_mems
            bindings.append((str(cpu), mem))
        return bindings

    raise ValueError(f"Unknown pin_mode: {pin_mode}")


def detect_pin_backend() -> str:
    """Select CPU/NUMA pinning backend: numactl -> taskset -> sched_setaffinity."""
    if shutil.which("numactl") is not None:
        return "numactl"
    if shutil.which("taskset") is not None:
        return "taskset"
    if hasattr(os, "sched_setaffinity"):
        return "sched_setaffinity"
    raise RuntimeError(
        "No CPU affinity mechanism available (neither numactl, taskset, nor os.sched_setaffinity); "
        "refusing to run unpinned socket-density benchmark"
    )


def run_parallel_probe(
    cmd: List[str],
    streams: int,
    frames_per_stream: int,
    stream_bindings: List[Tuple[str, str]],
    pin_backend: str,
    stat_cpus: List[int],
    work_dir: Optional[Path] = None,
) -> ProbeResult:
    procs_and_logs: List[Tuple[subprocess.Popen, IO[bytes]]] = []
    log_dir = str(work_dir) if work_dir is not None else None
    use_barrier = streams > 1
    r_fd = -1
    w_fd = -1
    busy0 = 0
    total0 = 0
    t0 = time.monotonic()

    try:
        if use_barrier:
            r_fd, w_fd = os.pipe()
        else:
            busy0, total0 = read_cpus_stat(stat_cpus)
            t0 = time.monotonic()

        for i in range(streams):
            cpu_list, mem_nodes = stream_bindings[i]
            preexec = None
            if pin_backend == "numactl":
                full_cmd = [
                    "numactl",
                    f"--physcpubind={cpu_list}",
                    f"--membind={mem_nodes}",
                ] + cmd
            elif pin_backend == "taskset":
                full_cmd = ["taskset", "-c", cpu_list] + cmd
            elif pin_backend == "sched_setaffinity":
                full_cmd = list(cmd)
                cpu_set = set(expand_cpulist(cpu_list))
                preexec = lambda cs=cpu_set: os.sched_setaffinity(0, cs)  # noqa: E731
            else:
                raise ValueError(f"Unsupported pin_backend: {pin_backend}")

            if use_barrier:
                # Hold all children on stdin EOF until every process is spawned,
                # then release all N streams simultaneously.
                launch_cmd = [
                    "/bin/sh",
                    "-c",
                    'read _; exec "$@" </dev/null',
                    "svt_sync",
                ] + full_cmd
                stdin_arg: Optional[int] = r_fd
            else:
                launch_cmd = full_cmd
                stdin_arg = subprocess.DEVNULL

            # Redirect each child's stdout+stderr to an unlinked temp file on ramdisk
            # so children never block on a full 64 KiB pipe during timed decode/encode
            # loops and the parent does not steal CPU cycles polling pipes.
            tf: IO[bytes] = tempfile.TemporaryFile(mode="w+b", dir=log_dir)
            try:
                p = subprocess.Popen(
                    launch_cmd,
                    stdin=stdin_arg,
                    stdout=tf,
                    stderr=subprocess.STDOUT,
                    preexec_fn=preexec,
                )
            except BaseException:
                tf.close()
                raise
            procs_and_logs.append((p, tf))
            ACTIVE_PROCS.append(p)

        if use_barrier:
            busy0, total0 = read_cpus_stat(stat_cpus)
            t0 = time.monotonic()
            os.close(w_fd)
            w_fd = -1
            os.close(r_fd)
            r_fd = -1

        pid_to_entry: Dict[int, Tuple[subprocess.Popen, IO[bytes]]] = {
            p.pid: (p, tf) for p, tf in procs_and_logs
        }
        exit_times: Dict[int, float] = {}
        max_rss_kb = 0

        while pid_to_entry:
            pid, status, rusage = os.wait4(-1, 0)
            if pid not in pid_to_entry:
                continue
            exit_times[pid] = time.monotonic()
            if rusage.ru_maxrss > max_rss_kb:
                max_rss_kb = rusage.ru_maxrss
            p, _ = pid_to_entry.pop(pid)
            p.returncode = (
                os.WEXITSTATUS(status) if os.WIFEXITED(status) else -os.WTERMSIG(status)
            )
            if p in ACTIVE_PROCS:
                ACTIVE_PROCS.remove(p)

        fps_vals: List[float] = []
        avg_lats: List[float] = []
        max_lats: List[float] = []
        intervals: List[Tuple[float, float]] = []
        proc_durs: List[float] = []
        errors = 0
        first_err_msg = ""

        for p, tf in procs_and_logs:
            tf.seek(0)
            combined = tf.read().decode("utf-8", errors="replace")
            tf.close()
            if p.returncode != 0:
                errors += 1
                if not first_err_msg:
                    first_err_msg = combined.strip()[-400:]
                continue
            m_fps = FPS_RE.findall(combined)
            if not m_fps:
                errors += 1
                if not first_err_msg:
                    first_err_msg = combined.strip()[-400:]
                continue
            fps = float(m_fps[-1])
            fps_vals.append(fps)
            t_end = exit_times.get(p.pid, time.monotonic())
            proc_dur = (frames_per_stream / fps) if fps > 0.0 else 0.0
            proc_durs.append(proc_dur)
            # Conservative overlap bounds: worst-case latest start assumes all slack
            # was launch delay; worst-case earliest end assumes all slack beyond
            # total_execution_time was post-stats teardown delay.
            m_exec = EXEC_TIME_RE.findall(combined)
            if m_exec:
                total_exec = float(m_exec[-1])
                worst_end = min(t_end, t0 + total_exec)
            else:
                worst_end = t_end
            worst_start = max(t0, t_end - proc_dur)
            intervals.append((worst_start, worst_end))
            m_lat = LAT_RE.search(combined)
            if m_lat:
                max_lats.append(float(m_lat.group(2)))
                avg_lats.append(float(m_lat.group(3)))
    finally:
        for fd in (w_fd, r_fd):
            if fd >= 0:
                try:
                    os.close(fd)
                except OSError:
                    pass
        for _, tf in procs_and_logs:
            try:
                if not tf.closed:
                    tf.close()
            except OSError:
                pass

    wall = max(time.monotonic() - t0, 1e-6)
    busy1, total1 = read_cpus_stat(stat_cpus)
    dt = total1 - total0
    cpu_load_pct = (100.0 * (busy1 - busy0) / dt) if dt > 0 else 0.0
    peak_rss_gb = max_rss_kb / (1024.0 * 1024.0)

    overlap_ratio = 1.0
    if streams > 1 and errors == 0 and len(intervals) == streams:
        latest_start = max(s for s, _ in intervals)
        earliest_end = min(e for _, e in intervals)
        overlap_sec = max(0.0, earliest_end - latest_start)
        min_dur = min(proc_durs) if proc_durs else 0.0
        overlap_ratio = (overlap_sec / min_dur) if min_dur > 0.0 else 0.0
        if overlap_ratio < MIN_OVERLAP_RATIO:
            print(
                f"    WARN: insufficient stream overlap for N={streams} "
                f"({overlap_ratio * 100.0:.0f}% < {MIN_OVERLAP_RATIO * 100.0:.0f}%, "
                f"common={overlap_sec:.2f}s); increase --frames for valid concurrency measurement",
                file=sys.stderr,
            )

    if errors > 0 and first_err_msg:
        print(
            f"    WARN: {errors}/{streams} stream(s) failed; sample stderr:\n{first_err_msg}",
            file=sys.stderr,
        )

    if not fps_vals:
        return ProbeResult(
            streams=streams,
            frames_per_stream=frames_per_stream,
            wall_sec=wall,
            errors=errors,
            min_fps=0.0,
            avg_fps=0.0,
            max_fps=0.0,
            sum_fps=0.0,
            wall_agg_fps=0.0,
            avg_lat_ms=0.0,
            max_lat_ms=0.0,
            cpu_load_pct=cpu_load_pct,
            overlap_ratio=overlap_ratio,
            peak_rss_gb=peak_rss_gb,
        )

    sum_fps = sum(fps_vals)
    wall_agg = (len(fps_vals) * frames_per_stream) / wall
    return ProbeResult(
        streams=streams,
        frames_per_stream=frames_per_stream,
        wall_sec=wall,
        errors=errors,
        min_fps=min(fps_vals),
        avg_fps=statistics.mean(fps_vals),
        max_fps=max(fps_vals),
        sum_fps=sum_fps,
        wall_agg_fps=wall_agg,
        avg_lat_ms=statistics.mean(avg_lats) if avg_lats else 0.0,
        max_lat_ms=max(max_lats) if max_lats else 0.0,
        cpu_load_pct=cpu_load_pct,
        overlap_ratio=overlap_ratio,
        peak_rss_gb=peak_rss_gb,
    )


def estimate_frame_bytes(fmt: str, w: int, h: int, bit_depth: int) -> int:
    if fmt == "v210":
        return ((w + 47) // 48) * 128 * h
    return sum(pw * ph * bps for pw, ph, bps in plane_specs(fmt, w, h, bit_depth))


def estimate_max_safe_streams(
    w: int,
    h: int,
    fmt: str,
    bit_depth: int,
    lp: int,
    avail_ram_gb: float,
    user_cap: int,
) -> int:
    # EncApp and DecApp allocate a 5-frame raw buffer pool upfront plus internal
    # codec/bitstream buffers and per-thread stacks.
    frame_bytes = estimate_frame_bytes(fmt, w, h, bit_depth)
    est_bytes = frame_bytes * 9 + (32 + 8 * max(1, lp)) * (1024**2)
    per_proc_gb = max(0.08, est_bytes / (1024**3))
    ram_cap = max(1, int((avail_ram_gb * 0.80) / per_proc_gb))
    if user_cap > 0:
        return min(user_cap, ram_cap)
    return ram_cap


# ---------------------------------------------------------------------------
# Search algorithm: find max concurrent streams until target_fps is broken
# ---------------------------------------------------------------------------
def benchmark_workload(
    case_label: str,
    res_label: str,
    op: str,
    fmt: str,
    bit_depth: int,
    bpp_label: str,
    cmd: List[str],
    frames: int,
    lp: int,
    topo: SocketTopology,
    pin_mode: str,
    use_smt: bool,
    pin_backend: str,
    target_fps: float,
    confirmation_steps: int,
    max_streams_cap: int,
    probes_rows: List[List[object]],
    work_dir: Optional[Path] = None,
    avail_ram_gb: float = 0.0,
) -> Dict[str, object]:
    phys_n = len(topo.phys_cpus)
    logical_n = len(topo.all_cpus)
    stat_cpus = topo.all_cpus if use_smt else topo.phys_cpus

    seen: Dict[int, ProbeResult] = {}

    def do_probe(
        n: int, phase: str, is_single: bool = False, use_cache: bool = True
    ) -> ProbeResult:
        if use_cache and not is_single and n in seen:
            return seen[n]
        bindings = build_stream_bindings(
            topo, n, pin_mode, use_smt, is_single=is_single
        )
        res = run_parallel_probe(
            cmd=cmd,
            streams=n,
            frames_per_stream=frames,
            stream_bindings=bindings,
            pin_backend=pin_backend,
            stat_cpus=stat_cpus,
            work_dir=work_dir,
        )
        ok = res.passes_target(target_fps)
        status = "PASS" if ok else "BROKEN"
        if res.errors > 0:
            status = f"ERR({res.errors})"
        elif not res.overlap_ok:
            status = f"LOW_OVERLAP({res.overlap_ratio * 100.0:.0f}%)"
        print(
            f"    [{phase:<11}] N={n:3d}  min={res.min_fps:6.2f}  avg={res.avg_fps:6.2f}  "
            f"max={res.max_fps:6.2f}  total_fps={res.sum_fps:7.1f}  cpu={res.cpu_load_pct:5.1f}%  "
            f"lat={res.avg_lat_ms:5.1f}/{res.max_lat_ms:5.1f}ms  wall={res.wall_sec:5.2f}s  [{status}]",
            flush=True,
        )
        probes_rows.append(
            [
                res_label,
                op,
                case_label,
                fmt,
                bit_depth,
                bpp_label,
                pin_mode,
                phase,
                n,
                frames,
                f"{res.min_fps:.2f}",
                f"{res.avg_fps:.2f}",
                f"{res.max_fps:.2f}",
                f"{res.sum_fps:.2f}",
                f"{res.wall_agg_fps:.2f}",
                f"{res.cpu_load_pct:.1f}",
                f"{res.avg_lat_ms:.2f}",
                f"{res.max_lat_ms:.2f}",
                f"{res.wall_sec:.2f}",
                res.errors,
                status,
            ]
        )
        if use_cache and not is_single:
            seen[n] = res
        if res.errors == 0 and not res.overlap_ok:
            raise RuntimeError(
                f"{op} concurrency probe at N={n} had insufficient stream overlap "
                f"({res.overlap_ratio * 100.0:.0f}% < {MIN_OVERLAP_RATIO * 100.0:.0f}%); "
                f"increase --frames for a valid concurrency measurement"
            )
        return res

    # 1) Single-stream baseline
    single = do_probe(1, "single", is_single=True)
    if single.errors > 0:
        raise RuntimeError(
            f"{op} 1-stream baseline failed for {case_label} "
            f"(errors={single.errors}); aborting benchmark"
        )
    if avail_ram_gb > 0.0 and single.peak_rss_gb > 0.0:
        measured_cap = max(1, int((avail_ram_gb * 0.80) / (single.peak_rss_gb * 1.15)))
        if measured_cap < max_streams_cap:
            print(
                f"    INFO: tightening max_streams_cap {max_streams_cap} -> {measured_cap} "
                f"based on baseline peak RSS ({single.peak_rss_gb * 1024.0:.1f} MiB)",
                flush=True,
            )
            max_streams_cap = measured_cap

    best_pass: Optional[ProbeResult] = None
    first_break: Optional[ProbeResult] = None

    if not single.passes_target(target_fps):
        first_break = single
    else:
        best_pass = single
        lo = 1
        hi: Optional[int] = None

        if max_streams_cap > 1:
            eff_phys = max(2, phys_n // max(1, lp))
            headroom = single.avg_fps / target_fps
            if headroom < 1.35:
                first_cand = 2
            elif headroom < 2.2:
                first_cand = max(2, min(eff_phys // 2, int(eff_phys * 0.4)))
            else:
                first_cand = eff_phys
            first_cand = max(2, min(first_cand, max_streams_cap))

            r0 = do_probe(first_cand, "bracket")
            if r0.passes_target(target_fps):
                lo = first_cand
            else:
                hi = first_cand

            pool_size = logical_n if use_smt else phys_n
            while hi is None and lo < max_streams_cap:
                ref_r = seen[lo]
                # Under per-cpu/per-core pinning, crossing a pool boundary wraps a second
                # stream onto an already-occupied CPU/core, creating a sharp cliff at lo+1.
                if (pin_mode == "cpu" and lo == pool_size) or (
                    pin_mode == "core" and lo in (phys_n, pool_size)
                ):
                    cand = lo + 1
                else:
                    est_min = int(math.floor((lo * ref_r.min_fps) / target_fps))
                    cand = max(lo + 1, est_min)
                    # Don't jump past hardware boundaries under per-core/per-cpu pinning;
                    # land on the boundary first so we don't overshoot into the wrap cliff.
                    if pin_mode == "core" and lo < phys_n < cand:
                        cand = phys_n
                    elif pin_mode in ("cpu", "core") and lo < pool_size < cand:
                        cand = pool_size
                cand = min(cand, max_streams_cap)
                if cand <= lo:
                    break
                r = do_probe(cand, "bracket")
                if r.passes_target(target_fps):
                    lo = cand
                else:
                    hi = cand

            # Interpolated search on (lo, hi): near saturation, frame time (1 / min_fps)
            # scales ~linearly with stream count N, so secant interpolation jumps straight
            # to the 60fps boundary instead of jumping 20 streams away. Fall back to
            # midpoint if the same bound stalls 2 steps in a row (guarantees O(log N)).
            stall_lo = 0
            stall_hi = 0
            while hi is not None and (hi - lo) > 1:
                f_lo = seen[lo].min_fps if lo in seen else single.min_fps
                f_hi = seen[hi].min_fps
                can_interp = (f_lo > 0.0) and (f_hi > 0.0) and (f_lo > f_hi)
                if can_interp:
                    t_lo = 1.0 / f_lo
                    t_hi = 1.0 / f_hi
                    t_tgt = 1.0 / target_fps
                    frac = (t_tgt - t_lo) / (t_hi - t_lo)
                    interp_cand = max(
                        lo + 1, min(hi - 1, int(round(lo + (hi - lo) * frac)))
                    )
                else:
                    interp_cand = (lo + hi) // 2

                # If interpolation already targets an immediate neighbor (lo+1 or hi-1),
                # test it directly rather than letting anti-stall midpoint jump away.
                if (stall_lo >= 2 or stall_hi >= 2) and interp_cand not in (
                    lo + 1,
                    hi - 1,
                ):
                    cand = (lo + hi) // 2
                    stall_lo = 0
                    stall_hi = 0
                else:
                    cand = interp_cand

                r = do_probe(cand, "search")
                if r.passes_target(target_fps):
                    lo = cand
                    stall_lo = 0
                    stall_hi += 1
                else:
                    hi = cand
                    stall_hi = 0
                    stall_lo += 1

        best_pass = seen.get(lo, single)
        if hi is not None:
            first_break = seen.get(hi)

    # Confirm the found stream count by repeating it confirmation_steps times
    # (if any run fails, step down N-1 and re-confirm)
    if best_pass is not None and confirmation_steps > 0:
        cand_n = best_pass.streams
        confirmed_runs: List[ProbeResult] = []
        while cand_n >= 1:
            confirmed_runs = []
            failed_run: Optional[ProbeResult] = None
            for rep in range(1, confirmation_steps + 1):
                r = do_probe(
                    cand_n,
                    f"confirm {rep}/{confirmation_steps}",
                    is_single=(cand_n == 1),
                    use_cache=False,
                )
                if r.passes_target(target_fps):
                    confirmed_runs.append(r)
                else:
                    failed_run = r
                    break
            if failed_run is None:
                break
            # Candidate failed confirmation -> treat it as broken and try cand_n - 1
            first_break = failed_run
            cand_n -= 1

        if cand_n >= 1 and len(confirmed_runs) == confirmation_steps:
            best_pass = ProbeResult(
                streams=cand_n,
                frames_per_stream=frames,
                wall_sec=statistics.mean(r.wall_sec for r in confirmed_runs),
                errors=0,
                min_fps=min(r.min_fps for r in confirmed_runs),
                avg_fps=statistics.mean(r.avg_fps for r in confirmed_runs),
                max_fps=max(r.max_fps for r in confirmed_runs),
                sum_fps=statistics.mean(r.sum_fps for r in confirmed_runs),
                wall_agg_fps=statistics.mean(r.wall_agg_fps for r in confirmed_runs),
                avg_lat_ms=statistics.mean(r.avg_lat_ms for r in confirmed_runs),
                max_lat_ms=max(r.max_lat_ms for r in confirmed_runs),
                cpu_load_pct=statistics.mean(r.cpu_load_pct for r in confirmed_runs),
            )
        else:
            best_pass = None

    max_streams = best_pass.streams if best_pass is not None else 0
    if best_pass is not None:
        brk_msg = (
            f"broken at N={first_break.streams} (min={first_break.min_fps:.2f} fps)"
            if first_break is not None
            else f"cap reached at N={max_streams_cap}"
        )
        conf_tag = (
            f" ({confirmation_steps}/{confirmation_steps} PASS)"
            if confirmation_steps > 0
            else ""
        )
        min_label = "worst_min" if confirmation_steps > 0 else "min"
        print(
            f"    ==> CONFIRMED MAX STREAMS @ >={target_fps:g}fps: {max_streams}{conf_tag}  "
            f"({min_label}={best_pass.min_fps:.2f}, avg={best_pass.avg_fps:.2f}, total={best_pass.sum_fps:.1f} fps, "
            f"cpu={best_pass.cpu_load_pct:.1f}%) | {brk_msg}",
            flush=True,
        )
    else:
        brk = first_break if first_break is not None else single
        print(
            f"    ==> MAX STREAMS @ >={target_fps:g}fps: 0  "
            f"(broken at N={brk.streams}, min={brk.min_fps:.2f} fps < {target_fps:g} fps)",
            flush=True,
        )

    return {
        "resolution": res_label,
        "op": op,
        "case": case_label,
        "fmt": fmt,
        "bit_depth": bit_depth,
        "bpp": bpp_label,
        "single": single,
        "best_pass": best_pass,
        "first_break": first_break,
        "max_streams": max_streams,
    }


def format_summary_table(
    results: List[Dict[str, object]],
    topo: SocketTopology,
    args: argparse.Namespace,
    res_label: str,
    git_commit: str,
    lib_info: str,
) -> str:
    tfps = f"{args.target_fps:g}"
    headers = [
        "Operation",
        "Case",
        "1-Stream FPS",
        f"Max {tfps}fps Streams",
        "Min / Avg FPS @ Max",
        "Total FPS @ Max",
        "CPU Load",
        "Lat Avg / Max (ms)",
        "Broken At",
    ]
    right_align = {2, 3, 4, 5, 6, 7}

    rows: List[List[str]] = []
    for r in results:
        single: ProbeResult = r["single"]  # type: ignore[assignment]
        best: Optional[ProbeResult] = r["best_pass"]  # type: ignore[assignment]
        brk: Optional[ProbeResult] = r["first_break"]  # type: ignore[assignment]
        if best is not None:
            max_s = str(best.streams)
            at_max = f"{best.min_fps:.1f} / {best.avg_fps:.1f}"
            tot_fps = f"{best.sum_fps:.0f}"
            cpu_str = f"{best.cpu_load_pct:.1f}%"
            lat_str = f"{best.avg_lat_ms:.1f} / {best.max_lat_ms:.1f}"
            brk_str = (
                f"N={brk.streams} ({brk.min_fps:.1f} fps)"
                if brk is not None
                else "cap reached"
            )
        else:
            fail_ref = brk if brk is not None else single
            max_s = "0"
            at_max = "N/A"
            tot_fps = f"{single.sum_fps:.0f}"
            cpu_str = f"{single.cpu_load_pct:.1f}%"
            lat_str = f"{single.avg_lat_ms:.1f} / {single.max_lat_ms:.1f}"
            brk_str = f"N={fail_ref.streams} ({fail_ref.min_fps:.1f} fps < {tfps})"
        rows.append(
            [
                str(r["op"]),
                str(r["case"]),
                f"{single.avg_fps:.1f}",
                max_s,
                at_max,
                tot_fps,
                cpu_str,
                lat_str,
                brk_str,
            ]
        )

    widths = [
        max(len(headers[i]), *(len(row[i]) for row in rows))
        for i in range(len(headers))
    ]

    def fmt_row(vals: List[str]) -> str:
        cells = [
            vals[i].rjust(widths[i]) if i in right_align else vals[i].ljust(widths[i])
            for i in range(len(vals))
        ]
        return "| " + " | ".join(cells) + " |"

    sep_cells = [
        ("-" * (widths[i] - 1) + ":") if i in right_align else ("-" * widths[i])
        for i in range(len(headers))
    ]
    sep_line = "| " + " | ".join(sep_cells) + " |"

    bpp_desc = "lossless" if args.lossless else f"{args.bpp:g} bpp"
    lines: List[str] = [
        f"Host      : {socket.gethostname()} ({topo.cpu_model})",
        (
            f"Socket    : {topo.socket_id} of {topo.total_sockets} "
            f"({len(topo.phys_cpus)} phys / {len(topo.all_cpus)} logical CPUs, "
            f"NUMA mems: {format_cpulist(topo.numa_nodes)}, SMT: {'ON' if not args.no_smt else 'OFF'})"
        ),
        (
            f"Config    : {res_label}, {args.format}, {args.bit_depth}-bit, {bpp_desc}, "
            f"--lp {args.lp}, --asm {args.asm}, --pin-mode {args.pin_mode}, target min_fps >= {tfps}"
        ),
        f"Git / Lib : {git_commit} | {lib_info}",
        f"Timestamp : {datetime.datetime.now().isoformat(timespec='seconds')}",
        "",
        fmt_row(headers),
        sep_line,
    ]
    for row in rows:
        lines.append(fmt_row(row))
    lines.append("")
    return "\n".join(lines)


# ---------------------------------------------------------------------------
# CLI & main
# ---------------------------------------------------------------------------
def parse_resolution(spec: str) -> Tuple[int, int, str]:
    s = spec.strip().lower()
    if s in RESOLUTIONS:
        w, h = RESOLUTIONS[s]
        return w, h, s
    m = re.match(r"^(\d+)x(\d+)$", s)
    if m:
        w, h = int(m.group(1)), int(m.group(2))
        if w > 0 and h > 0:
            return w, h, f"{w}x{h}"
    raise argparse.ArgumentTypeError(
        f"Invalid resolution '{spec}' (use 1080p, 2160p, or positive WxH)"
    )


def parse_args() -> argparse.Namespace:
    script_dir = Path(__file__).resolve().parent
    repo_root = script_dir.parent.parent

    p = argparse.ArgumentParser(
        description=(
            "Measure max concurrent SVT-JPEG-XS streams on a single CPU socket until --target-fps breaks "
            "(for one explicitly specified format/resolution/BPP configuration)."
        ),
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=(
            "Examples:\n"
            "  # 1080p60 10-bit 4:2:2 at 3.0 bpp (encode + decode, --lp 1):\n"
            "  %(prog)s --format yuv422 --bit-depth 10 --resolution 1080p --bpp 3.0\n\n"
            "  # 2160p60 10-bit 4:2:2 at 4.0 bpp (decode only, pinned per physical core):\n"
            "  %(prog)s --format yuv422 --bit-depth 10 --resolution 2160p --bpp 4.0 --op decode --pin-mode core\n\n"
            "  # 1080p60 10-bit 4:2:2 lossless:\n"
            "  %(prog)s --format yuv422 --bit-depth 10 --resolution 1080p --lossless\n"
        ),
    )

    # Workload definition (single case)
    wg = p.add_argument_group("workload (required: --format)")
    wg.add_argument(
        "--format",
        required=True,
        choices=(
            "yuv422",
            "yuv420",
            "yuva422",
            "rgba",
            "rgb",
            "yuv444",
            "yuva444",
            "v210",
        ),
        help="Pixel / colour format to test",
    )
    wg.add_argument(
        "--bit-depth",
        type=int,
        choices=(8, 10),
        default=None,
        help="Bit depth (default: 10 for yuv422/yuv420/v210, 8 for yuva422/rgba/rgb/yuv444/yuva444)",
    )
    wg.add_argument(
        "--resolution",
        default="1080p",
        help="Frame resolution: 1080p, 2160p, or WxH (default: 1080p)",
    )
    wg.add_argument(
        "--bpp",
        type=float,
        default=3.0,
        help="Target bits per pixel, e.g. 3.0 or 4.0 (default: 3.0; ignored if --lossless)",
    )
    wg.add_argument(
        "--lossless",
        action="store_true",
        help="Enable true lossless coding (--rc 0 --lossless 1)",
    )
    wg.add_argument(
        "--msb-aligned",
        action="store_true",
        help="Enable MSB-aligned 10-bit input/output (--input-msb-aligned 1 / --output-msb-aligned 1)",
    )
    wg.add_argument(
        "--color-transform",
        action="store_true",
        help="Enable encoder-side reversible colour transform (--color-transform 1 --profile latency; for rgb)",
    )
    wg.add_argument(
        "--op",
        default="both",
        choices=("encode", "decode", "both"),
        help="Operation(s) to measure: encode, decode, or both (default: both)",
    )
    wg.add_argument(
        "--input",
        default=None,
        help="Optional path to a custom raw YUV/V210 input file (skips auto-selection/synthesis)",
    )
    wg.add_argument(
        "--extra-enc",
        default="",
        help="Optional extra flags passed to SvtJpegxsEncApp (quoted string)",
    )
    wg.add_argument(
        "--extra-dec",
        default="",
        help="Optional extra flags passed to SvtJpegxsDecApp (quoted string)",
    )

    # Codec & hardware placement
    hw = p.add_argument_group("codec & CPU placement")
    hw.add_argument(
        "--lp",
        type=int,
        default=1,
        help="Thread scaling parameter --lp per stream (default: 1)",
    )
    hw.add_argument(
        "--asm",
        default="avx512",
        choices=("avx512", "avx2", "sse", "c", "max"),
        help="SIMD level passed to --asm (default: avx512)",
    )
    hw.add_argument(
        "--pin-mode",
        default="socket",
        choices=("socket", "core", "cpu"),
        help=(
            "CPU pinning strategy per stream: "
            "socket = all streams pinned to the socket CPU mask (default); "
            "core = stream i pinned to physical core i (+ its SMT sibling) & its local NUMA node; "
            "cpu = stream i pinned to 1 logical CPU (primary siblings first, then SMT) & its local NUMA node"
        ),
    )
    hw.add_argument(
        "--no-smt",
        action="store_true",
        help="Restrict multi-stream runs to physical cores only (disable SMT threads)",
    )

    # Real-time threshold & frames
    sg = p.add_argument_group("target FPS & frames")
    sg.add_argument(
        "--target-fps",
        type=float,
        default=60.0,
        help="Per-stream FPS threshold; finds max streams where every stream stays >= this FPS (default: 60.0)",
    )
    sg.add_argument(
        "--frames",
        type=int,
        default=600,
        help="Number of frames per stream (default: 600)",
    )
    sg.add_argument(
        "--confirmation-steps",
        type=int,
        default=3,
        help="Repeat final max-streams count this many times to confirm stability (0 to disable, default: 3)",
    )
    sg.add_argument(
        "--max-streams",
        type=int,
        default=0,
        help="Optional upper cap on concurrent streams (0 = auto RAM-safe limit)",
    )

    # Paths & environment
    eg = p.add_argument_group("paths & environment")
    eg.add_argument(
        "--samples-dir",
        default="/opt/samples",
        help="Path to samples directory containing encoder_tests/ (default: /opt/samples)",
    )
    eg.add_argument(
        "--bin-dir",
        default=str(repo_root / "Bin/Release"),
        help="Directory containing SvtJpegxsEncApp and SvtJpegxsDecApp (default: Bin/Release)",
    )
    eg.add_argument(
        "--no-governor",
        action="store_true",
        help="Do not attempt to pin CPU frequency governor to 'performance'",
    )
    eg.add_argument(
        "--tmp-dir",
        default=None,
        help="Override scratch directory (disables automatic tmpfs mount)",
    )
    eg.add_argument(
        "--ramdisk-gb",
        type=int,
        default=4,
        help="Size in GiB of socket-local tmpfs ramdisk (default: 4)",
    )
    eg.add_argument(
        "--out-dir",
        default=None,
        help="Optional output directory to save summary.md, summary.csv, and probes.csv",
    )
    return p.parse_args()


def main() -> int:
    args = parse_args()
    script_dir = Path(__file__).resolve().parent
    repo_root = script_dir.parent.parent

    if args.bit_depth is None:
        args.bit_depth = DEFAULT_DEPTH_BY_FMT[args.format]

    w, h, res_label = parse_resolution(args.resolution)

    enc_app = (Path(args.bin_dir) / "SvtJpegxsEncApp").resolve()
    dec_app = (Path(args.bin_dir) / "SvtJpegxsDecApp").resolve()
    samples_dir = Path(args.samples_dir)

    for binary in (enc_app, dec_app):
        if not binary.is_file():
            print(f"ERROR: binary not found: {binary}", file=sys.stderr)
            return 1

    if not args.input and not samples_dir.is_dir():
        print(
            f"ERROR: samples dir not found: {samples_dir} (or pass --input)",
            file=sys.stderr,
        )
        return 1

    if args.msb_aligned:
        if args.bit_depth <= 8:
            print(
                "ERROR: --msb-aligned is only supported for >8-bit (10-bit) formats",
                file=sys.stderr,
            )
            return 1
        if args.format == "v210":
            print(
                "ERROR: --msb-aligned is not supported together with v210 format",
                file=sys.stderr,
            )
            return 1
        if args.lossless:
            print(
                "ERROR: --msb-aligned is not supported together with --lossless",
                file=sys.stderr,
            )
            return 1

    # Assemble encoder/decoder extra args
    extra_enc: List[str] = []
    extra_dec: List[str] = []
    if args.lossless:
        extra_enc.extend(["--rc", "0", "--lossless", "1"])
    if args.msb_aligned:
        extra_enc.extend(["--input-msb-aligned", "1"])
        extra_dec.extend(["--output-msb-aligned", "1"])
    if args.color_transform:
        extra_enc.extend(["--color-transform", "1", "--profile", "latency"])
    if args.format == "v210":
        extra_dec.extend(["--output-format", "v210"])
    if args.extra_enc:
        extra_enc.extend(shlex.split(args.extra_enc))
    if args.extra_dec:
        extra_dec.extend(shlex.split(args.extra_dec))

    bpp_label = "lossless" if args.lossless else f"{args.bpp:g}bpp"
    tags = [res_label, f"{args.format}_{args.bit_depth}b", bpp_label]
    if args.msb_aligned:
        tags.append("msb")
    if args.color_transform:
        tags.append("rct")
    case_label = "_".join(tags)

    frames = args.frames
    if frames <= 0:
        print("ERROR: --frames must be > 0", file=sys.stderr)
        return 1
    if args.confirmation_steps < 0:
        print("ERROR: --confirmation-steps must be >= 0", file=sys.stderr)
        return 1
    if not math.isfinite(args.target_fps) or args.target_fps <= 0.0:
        print("ERROR: --target-fps must be a finite number > 0", file=sys.stderr)
        return 1
    if not args.lossless and (not math.isfinite(args.bpp) or args.bpp <= 0.0):
        print("ERROR: --bpp must be a finite number > 0", file=sys.stderr)
        return 1
    if args.lp <= 0:
        print("ERROR: --lp must be > 0", file=sys.stderr)
        return 1
    if args.ramdisk_gb <= 0:
        print("ERROR: --ramdisk-gb must be > 0", file=sys.stderr)
        return 1

    ops_list = ["ENCODE", "DECODE"] if args.op == "both" else [args.op.upper()]

    topo = detect_socket_topology(None)
    try:
        pin_backend = detect_pin_backend()
    except RuntimeError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1
    if pin_backend != "numactl":
        print(
            f"WARN: numactl not found in PATH - pinning CPUs with {pin_backend} "
            f"(NUMA --membind will not be enforced)",
            file=sys.stderr,
        )

    lib_info = "unknown"
    try:
        ldd_out = subprocess.check_output(
            ["ldd", str(enc_app)], text=True, stderr=subprocess.STDOUT
        )
        for line in ldd_out.splitlines():
            if "libSvtJpegxs" in line:
                lib_info = line.strip()
                break
    except Exception:
        pass

    git_commit = get_git_commit(repo_root)
    avail_ram_gb = get_bound_avail_ram_gb(topo, args.pin_mode)
    max_cap = estimate_max_safe_streams(
        w, h, args.format, args.bit_depth, args.lp, avail_ram_gb, args.max_streams
    )

    print("=" * 88)
    print("SVT-JPEG-XS Socket Density Benchmark")
    print(f"  Host         : {socket.gethostname()} ({topo.cpu_model})")
    print(
        f"  Socket       : {topo.socket_id} of {topo.total_sockets} | "
        f"{len(topo.phys_cpus)} phys / {len(topo.all_cpus)} logical CPUs | "
        f"NUMA mems: {format_cpulist(topo.numa_nodes)} | SMT: {'ON' if not args.no_smt else 'OFF'}"
    )
    print(f"  Avail RAM    : {avail_ram_gb:.1f} GiB (max_cap={max_cap} streams)")
    print(f"  Binary / Lib : {enc_app} ({lib_info})")
    print(f"  Git Commit   : {git_commit}")
    print(f"  Workload     : {case_label} ({w}x{h}, ops={ops_list}, frames={frames})")
    print(
        f"  Settings     : --lp {args.lp}, --asm {args.asm}, --pin-mode {args.pin_mode}, "
        f"target min_fps >= {args.target_fps:g}"
    )
    print("=" * 88)

    env = RunEnvironment(
        topo=topo,
        use_governor=not args.no_governor,
        tmp_dir_override=args.tmp_dir,
        ramdisk_size_gb=args.ramdisk_gb,
    )

    def handle_signal(signum, _frame):
        print(
            f"\nCaught signal {signum}, terminating active processes and cleaning up...",
            file=sys.stderr,
        )
        raise SystemExit(128 + signum)

    signal.signal(signal.SIGINT, handle_signal)
    signal.signal(signal.SIGTERM, handle_signal)

    try:
        work_dir = env.setup()
        input_on_ramdisk, is_short_synth = prepare_input_file(
            fmt=args.format,
            bit_depth=args.bit_depth,
            w=w,
            h=h,
            custom_input=args.input,
            samples_dir=samples_dir,
            work_dir=work_dir,
            enc_app=enc_app,
            dec_app=dec_app,
            asm_level=args.asm,
            msb_aligned=args.msb_aligned,
        )
        jxs_on_ramdisk = work_dir / f"stream_{case_label}.jxs"

        probes_rows: List[List[object]] = []
        results: List[Dict[str, object]] = []

        if "ENCODE" in ops_list:
            print(
                f"\n-> ENCODE ({case_label}, {frames} frames/stream, --lp {args.lp}, --asm {args.asm}):"
            )
            enc_cmd = [
                str(enc_app),
                "-i",
                str(input_on_ramdisk),
                "-w",
                str(w),
                "-h",
                str(h),
                "--input-depth",
                str(args.bit_depth),
                "--colour-format",
                args.format,
                "--bpp",
                f"{args.bpp:g}",
                "-n",
                str(frames),
                "--lp",
                str(args.lp),
                "--asm",
                args.asm,
                "--no-progress",
                "1",
            ] + extra_enc

            results.append(
                benchmark_workload(
                    case_label=case_label,
                    res_label=res_label,
                    op="ENCODE",
                    fmt=args.format,
                    bit_depth=args.bit_depth,
                    bpp_label=bpp_label,
                    cmd=enc_cmd,
                    frames=frames,
                    lp=args.lp,
                    topo=topo,
                    pin_mode=args.pin_mode,
                    use_smt=not args.no_smt,
                    pin_backend=pin_backend,
                    target_fps=args.target_fps,
                    confirmation_steps=args.confirmation_steps,
                    max_streams_cap=max_cap,
                    probes_rows=probes_rows,
                    work_dir=work_dir,
                    avail_ram_gb=avail_ram_gb,
                )
            )

        if "DECODE" in ops_list:
            prep_frames = 5 if (w > 1920 or args.lossless or is_short_synth) else 15
            prep_cmd = [
                str(enc_app),
                "-i",
                str(input_on_ramdisk),
                "-b",
                str(jxs_on_ramdisk),
                "-w",
                str(w),
                "-h",
                str(h),
                "--input-depth",
                str(args.bit_depth),
                "--colour-format",
                args.format,
                "--bpp",
                f"{args.bpp:g}",
                "-n",
                str(prep_frames),
                "--lp",
                "8",
                "--asm",
                args.asm,
                "--no-progress",
                "1",
            ] + extra_enc
            subprocess.run(
                prep_cmd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE
            )

            print(
                f"\n-> DECODE ({case_label}, {frames} frames/stream, --lp {args.lp}, --asm {args.asm}):"
            )
            dec_cmd = [
                str(dec_app),
                "-i",
                str(jxs_on_ramdisk),
                "-n",
                str(frames),
                "--lp",
                str(args.lp),
                "--asm",
                args.asm,
            ] + extra_dec

            results.append(
                benchmark_workload(
                    case_label=case_label,
                    res_label=res_label,
                    op="DECODE",
                    fmt=args.format,
                    bit_depth=args.bit_depth,
                    bpp_label=bpp_label,
                    cmd=dec_cmd,
                    frames=frames,
                    lp=args.lp,
                    topo=topo,
                    pin_mode=args.pin_mode,
                    use_smt=not args.no_smt,
                    pin_backend=pin_backend,
                    target_fps=args.target_fps,
                    confirmation_steps=args.confirmation_steps,
                    max_streams_cap=max_cap,
                    probes_rows=probes_rows,
                    work_dir=work_dir,
                    avail_ram_gb=avail_ram_gb,
                )
            )

        md_text = format_summary_table(
            results, topo, args, res_label, git_commit, lib_info
        )
        print("\n" + "=" * 88)
        print(md_text.rstrip())
        print("=" * 88)

        if args.out_dir:
            out_dir = Path(args.out_dir)
            out_dir.mkdir(parents=True, exist_ok=True)
            md_path = out_dir / "summary.md"
            summary_csv_path = out_dir / "summary.csv"
            probes_csv_path = out_dir / "probes.csv"

            md_path.write_text(md_text, encoding="utf-8")

            with open(probes_csv_path, "w", newline="", encoding="utf-8") as pf:
                pw = csv.writer(pf)
                pw.writerow(
                    [
                        "Resolution",
                        "Operation",
                        "Case",
                        "Format",
                        "BitDepth",
                        "BPP",
                        "PinMode",
                        "Phase",
                        "Streams",
                        "FramesPerStream",
                        "Min_FPS",
                        "Avg_FPS",
                        "Max_FPS",
                        "Total_FPS",
                        "WallAgg_FPS",
                        "CPU_Load_Pct",
                        "AvgLat_ms",
                        "MaxLat_ms",
                        "Wall_sec",
                        "Errors",
                        "Status",
                    ]
                )
                pw.writerows(probes_rows)

            with open(summary_csv_path, "w", newline="", encoding="utf-8") as sf:
                sw = csv.writer(sf)
                sw.writerow(
                    [
                        "Resolution",
                        "Operation",
                        "Case",
                        "Format",
                        "BitDepth",
                        "BPP",
                        "LP",
                        "AsmLevel",
                        "PinMode",
                        "Target_FPS",
                        "SocketID",
                        "PhysCores",
                        "LogicalCPUs",
                        "Single_FPS",
                        "Single_AvgLat_ms",
                        "Max_Streams",
                        "AtMax_MinFPS",
                        "AtMax_AvgFPS",
                        "AtMax_MaxFPS",
                        "AtMax_TotalFPS",
                        "AtMax_WallAggFPS",
                        "AtMax_CPULoad_Pct",
                        "AtMax_AvgLat_ms",
                        "AtMax_MaxLat_ms",
                        "BrokenAt_Streams",
                        "BrokenAt_MinFPS",
                        "BrokenAt_AvgFPS",
                    ]
                )
                for r in results:
                    single: ProbeResult = r["single"]  # type: ignore[assignment]
                    best: Optional[ProbeResult] = r["best_pass"]  # type: ignore[assignment]
                    brk: Optional[ProbeResult] = r["first_break"]  # type: ignore[assignment]
                    sw.writerow(
                        [
                            r["resolution"],
                            r["op"],
                            r["case"],
                            r["fmt"],
                            r["bit_depth"],
                            r["bpp"],
                            args.lp,
                            args.asm,
                            args.pin_mode,
                            f"{args.target_fps:g}",
                            topo.socket_id,
                            len(topo.phys_cpus),
                            len(topo.all_cpus),
                            f"{single.avg_fps:.2f}",
                            f"{single.avg_lat_ms:.2f}",
                            best.streams if best else 0,
                            f"{best.min_fps:.2f}" if best else "0.00",
                            f"{best.avg_fps:.2f}" if best else "0.00",
                            f"{best.max_fps:.2f}" if best else "0.00",
                            f"{best.sum_fps:.2f}" if best else "0.00",
                            f"{best.wall_agg_fps:.2f}" if best else "0.00",
                            (
                                f"{best.cpu_load_pct:.1f}"
                                if best
                                else f"{single.cpu_load_pct:.1f}"
                            ),
                            f"{best.avg_lat_ms:.2f}" if best else "0.00",
                            f"{best.max_lat_ms:.2f}" if best else "0.00",
                            brk.streams if brk else "",
                            f"{brk.min_fps:.2f}" if brk else "",
                            f"{brk.avg_fps:.2f}" if brk else "",
                        ]
                    )

            print(f"Saved: {md_path}, {summary_csv_path}, {probes_csv_path}")

        return 0
    except (RuntimeError, ValueError, FileNotFoundError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1
    except subprocess.CalledProcessError as exc:
        err_out = ""
        if exc.stderr:
            err_out = (
                exc.stderr.decode("utf-8", errors="replace")
                if isinstance(exc.stderr, bytes)
                else str(exc.stderr)
            ).strip()[-400:]
        print(
            f"ERROR: command failed (rc={exc.returncode}): {exc.cmd}"
            + (f"\n{err_out}" if err_out else ""),
            file=sys.stderr,
        )
        return 1
    finally:
        with _defer_signals():
            kill_active_procs()
            env.cleanup()


if __name__ == "__main__":
    sys.exit(main())
