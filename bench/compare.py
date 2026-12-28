#!/usr/bin/env python3
"""The same workloads on this allocator, on the system's, and on any of jemalloc, mimalloc and tcmalloc that is installed.

    python3 bench/compare.py build/libkmalloc.so [scale [rounds]]

Every number is the best of a few rounds, taken in turn (so that a busy moment does not hit one allocator only)."""
import glob
import os
import subprocess
import sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
WORKLOADS = ["pairs", "mixed", "trees", "growing", "large", "mixed-4t", "handoff-4t"]
OTHERS = {"jemalloc": "libjemalloc.so.*", "mimalloc": "libmimalloc.so.*", "tcmalloc": "libtcmalloc_minimal.so.*"}
VARIABLE = "DYLD_INSERT_LIBRARIES" if sys.platform == "darwin" else "LD_PRELOAD"


def main():
    lib = os.path.abspath(sys.argv[1])
    scale = sys.argv[2] if len(sys.argv) > 2 else "0.5"
    rounds = int(sys.argv[3]) if len(sys.argv) > 3 else 3
    libs = {"system": None, "kmalloc": lib}
    if sys.platform != "darwin":
        for name, pattern in OTHERS.items():
            found = sorted(glob.glob("/usr/lib/*/" + pattern))
            if found:
                libs[name] = found[0]
    best = {}
    for _ in range(rounds):
        for w in WORKLOADS:
            for name, path in libs.items():
                env = dict(os.environ)
                if path:
                    env[VARIABLE] = path
                out = subprocess.run([os.path.join(ROOT, "build", "bench"), w, scale], env=env, capture_output=True, text=True, check=True).stdout.split()
                speed, rss = float(out[0]) / 1e6, int(out[1]) / 1024
                old = best.get((w, name), (0, 1e9))
                best[w, name] = (max(old[0], speed), min(old[1], rss))
    print("Million operations per second (peak resident memory in MiB)\n")
    print("| workload | " + " | ".join(libs) + " |")
    print("|---|" + "---:|" * len(libs))
    for w in WORKLOADS:
        print("| %s | %s |" % (w, " | ".join("%s (%.1f)" % ("%.0f" % best[w, n][0] if best[w, n][0] >= 100 else "%.3g" % best[w, n][0], best[w, n][1]) for n in libs)))


if __name__ == "__main__":
    main()
