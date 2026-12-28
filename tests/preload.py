#!/usr/bin/env python3
"""Real programs on this allocator: they must do exactly what they do on the system's.

    python3 tests/preload.py build/libkmalloc.so [part of a name]

Every program runs three times: as it is, with the library preloaded, and with the library filling memory with junk when it is given out and taken back
(KMALLOC_JUNK=1).  Output and exit status must be the same, byte for byte.  The library writes a line to a file when a process that used it ends; without
such a line the run does not count, since a library that was never loaded would pass every comparison.

A program that is not installed, or into which the system does not let us load a library (macOS protects its own), is skipped; with KMALLOC_REQUIRE=1
nothing may be skipped."""
import hashlib
import os
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
MAC = sys.platform == "darwin"
VARIABLE = "DYLD_INSERT_LIBRARIES" if MAC else "LD_PRELOAD"

PYTHON = r"""
import collections, hashlib, json, random, re, threading, zlib
r = random.Random(1)
d = {str(r.random()): [r.randrange(10**9) for _ in range(r.randrange(20))] for _ in range(20000)}
t = json.dumps(d, sort_keys=True)
assert json.loads(t) == d
words = collections.Counter(re.findall(r"\d{3}", t))
out = {}
def work(i):
    q = random.Random(i)
    parts = [bytes(q.randrange(256) for _ in range(q.randrange(300))) for _ in range(3000)]
    parts.sort()
    out[i] = hashlib.sha256(zlib.compress(b"".join(parts), 9)).hexdigest()
ts = [threading.Thread(target=work, args=(i,)) for i in range(4)]
[x.start() for x in ts]; [x.join() for x in ts]
print(hashlib.sha256(t.encode()).hexdigest(), words.most_common(5), sorted(out.items()), (3 ** 200000 // 7 ** 9999) % 10 ** 30)
"""
CXX = r"""
#include <algorithm>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
struct alignas(256) Wide { double x[32]; };
static unsigned long work(unsigned seed) {
    std::map<std::string, std::vector<int>> m;
    std::unordered_map<unsigned, std::shared_ptr<std::string>> u;
    unsigned long h = seed;
    for (int i = 0; i < 60000; i++) {
        h = h * 6364136223846793005UL + 1442695040888963407UL;
        m[std::to_string(h >> 50)].push_back(i);
        u[h >> 48] = std::make_shared<std::string>(h >> 58, 'x');
        if (i % 3 == 0) m.erase(std::to_string(h >> 51));
        if (i % 1000 == 0) { auto w = std::make_unique<Wide>(); if ((unsigned long)w.get() % 256) std::abort(); }
    }
    for (auto &p : m) for (int v : p.second) h = h * 31 + v + p.first.size();
    std::vector<unsigned> keys;
    for (auto &p : u) keys.push_back(p.first + p.second->size());
    std::sort(keys.begin(), keys.end());
    for (unsigned k : keys) h = h * 31 + k;
    return h;
}
int main() {
    unsigned long r[4];
    std::vector<std::thread> t;
    for (int i = 0; i < 4; i++) t.emplace_back([&r, i] { r[i] = work(i + 1); });
    for (auto &x : t) x.join();
    for (auto x : r) std::cout << x << "\n";
}
"""
PERL = 'my %h; my $s = 7; for (1..200000) { $s = ($s * 1103515245 + 12345) % 2147483648; $h{$s % 50000} .= chr(65 + $s % 26); } my $c = 0; for (sort { $a <=> $b } keys %h) { $c = ($c * 33 + length($h{$_}) + ord($h{$_})) % 1000000007 } print "$c ", scalar(keys %h), "\\n";'
NODE = 'const m=new Map();let s=7;for(let i=0;i<300000;i++){s=(s*48271)%2147483647;m.set(s%70000,Buffer.alloc(s%300,i&255).toString("base64"))}console.log(m.size,require("crypto").createHash("sha256").update(JSON.stringify([...m].sort((a,b)=>a[0]-b[0]))).digest("hex"))'
RUBY = 'h={};s=7;200000.times{|i|s=(s*48271)%2147483647;(h[s%40000]||="")<<(65+s%26)};puts h.size,h.sort.map{|k,v|k*v.size}.sum'
SQL = "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT, c REAL); WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<60000) INSERT INTO t SELECT i, hex(i*7919), i*0.5 FROM n; CREATE INDEX x ON t(b); SELECT substr(b,1,2), count(*), sum(c), max(b) FROM t GROUP BY 1 ORDER BY 1; SELECT count(*) FROM t p JOIN t q ON p.b = q.b; PRAGMA integrity_check;"


def programs(d):
    """(name, what must be installed, shell command run in a directory of its own).  $IN is a text file of a few megabytes."""
    cc, cxx = os.environ.get("CC", "cc"), os.environ.get("CXX", "c++")
    if MAC:                         # /usr/bin/cc is a protected program that starts this one
        cc, cxx = "/Library/Developer/CommandLineTools/usr/bin/clang", "/Library/Developer/CommandLineTools/usr/bin/clang++"
        sdk = "-isysroot /Library/Developer/CommandLineTools/SDKs/MacOSX.sdk "
    else:
        sdk = ""
    return [
        ("python (every object from malloc)", [sys.executable], "PYTHONMALLOC=malloc '%s' '%s/p.py'" % (sys.executable, d)),
        ("python (its own allocator on top)", [sys.executable], "'%s' '%s/p.py'" % (sys.executable, d)),
        ("the C compiler, compiling this allocator", [cc], "%s %s-std=gnu11 -O2 -I'%s/include' -c -o o.o '%s/src/kmalloc.c' && cat o.o" % (cc, sdk, ROOT, ROOT)),
        ("the C++ compiler", [cxx], "%s %s-std=c++17 -O1 -c -o o.o '%s/p.cc' && cat o.o" % (cxx, sdk, d)),
        ("a C++ program with threads", [cxx], "'%s/p'" % d),
        ("perl", ["perl"], "perl -e '%s'" % PERL),
        ("node", ["node"], "node -e '%s'" % NODE),
        ("ruby", ["ruby"], "ruby -e '%s'" % RUBY),
        ("sqlite", ["sqlite3"], "sqlite3 :memory: '%s'" % SQL),
        ("git", ["git"], "git clone -q --bare --no-local '%s' r.git && cd r.git && git gc -q --aggressive && git fsck --full 2>&1 && git log -p --stat --format='%%H %%an %%s'" % ROOT),
        ("sort, in parallel", ["sort"], 'LC_ALL=C sort -S 20M "$IN" && LC_ALL=C sort -k2 -r "$IN" | uniq -c'),
        ("grep, sed and awk", ["grep", "sed", "awk"], r'''grep -cE "(1|2).*[a-f]{3}" "$IN"; sed -E "s/([0-9a-f]{4})(.)/\2\1/g" "$IN" | awk '{n[substr($0,1,3)]+=length($2)} END {for (k in n) print k, n[k]}' | LC_ALL=C sort'''),
        ("xz and back", ["xz"], 'xz -3 -T4 -c "$IN" > x.xz && cat x.xz && xz -dc x.xz'),
        ("tar and gzip", ["tar", "gzip"], "tar -cf - -C '%s' src tests bench | gzip -n9 | gzip -dc | tar -tf -" % ROOT),
        ("openssl", ["openssl"], 'openssl enc -aes-256-ctr -K 00 -iv 00 -in "$IN" 2>/dev/null | openssl dgst -sha512 && openssl list -digest-commands'),
        ("jq", ["jq"], """jq -n -c '[range(20000) | {k: (. * 7919 % 1000 | tostring), v: .}] | group_by(.k) | map({(.[0].k): (map(.v) | add)}) | add'"""),
        ("bash", ["bash"], 'bash -c \'for i in $(seq 3000); do a[$((i * 7 % 1000))]="${a[$((i * 7 % 1000))]}$i"; s="$s${a[i % 1000]:0:3}"; done; echo "$s"; echo "${#a[@]}"\''),
    ]


def run(command, d, extra):
    """Run it in a directory of its own; return (exit status, output)."""
    with tempfile.TemporaryDirectory(dir=d) as cwd:
        # The shell itself runs without the library (on macOS it would strip the variable), so the variable is set inside.
        setup = "".join("export %s='%s'; " % kv for kv in extra.items())
        p = subprocess.run(["/bin/sh", "-c", setup + command], cwd=cwd, env=dict(os.environ, IN=os.path.join(d, "in.txt")), stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=600)
        return p.returncode, p.stdout, p.stderr


def compare(item, d, lib, number):
    name, needs, command = item
    missing = [x for x in needs if not shutil.which(x)]
    if missing:
        return name, "skip", "not installed: " + ", ".join(missing)
    want = run(command, d, {})
    if want[0]:
        return name, "FAIL", "it fails without the library: " + want[2].decode(errors="replace")[-300:]
    peak = 0
    for junk in "01":
        log = os.path.join(d, "stats-%d-%s" % (number, junk))
        got = run(command, d, {VARIABLE: lib, "KMALLOC_STATS": log, "KMALLOC_JUNK": junk})
        lines = open(log).read().splitlines() if os.path.exists(log) else []
        if got[:2] != want[:2]:
            return name, "FAIL", "junk=%s: status %d, %d bytes of output (%s) instead of %d (%s): %s" % (
                junk, got[0], len(got[1]), hashlib.sha256(got[1]).hexdigest()[:12], len(want[1]), hashlib.sha256(want[1]).hexdigest()[:12], got[2].decode(errors="replace")[-400:])
        if not lines:
            return name, "skip", "the library was not loaded (a protected program?)"
        peak = max([peak] + [int(x.split("peak ")[1].split()[0]) for x in lines])
    return name, "ok", "%d bytes of output, %d processes, largest heap %d MiB" % (len(want[1]), len(lines), peak // 1024)


def main():
    lib = os.path.abspath(sys.argv[1])
    only = sys.argv[2] if len(sys.argv) > 2 else ""
    with tempfile.TemporaryDirectory() as d:
        with open(os.path.join(d, "p.py"), "w") as fh:
            fh.write(PYTHON)
        with open(os.path.join(d, "p.cc"), "w") as fh:
            fh.write(CXX)
        if shutil.which(os.environ.get("CXX", "c++")):
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-O1", "-pthread", "-o", os.path.join(d, "p"), os.path.join(d, "p.cc")], check=True)
        with open(os.path.join(d, "in.txt"), "w") as fh:
            for i in range(60000):
                h = hashlib.md5(b"%d" % (i % 50000)).hexdigest()
                fh.write("%s %s %d\n" % (h[:9], h[9:28], i % 777))
        chosen = [p for p in programs(d) if only in p[0]]
        with ThreadPoolExecutor(2 if MAC else os.cpu_count() or 2) as pool:
            results = list(pool.map(lambda x: compare(x[1], d, lib, x[0]), enumerate(chosen)))
    for name, verdict, detail in results:
        print("%-5s %-42s %s" % (verdict, name, detail))
    bad = [r for r in results if r[1] == "FAIL" or (r[1] == "skip" and os.environ.get("KMALLOC_REQUIRE") == "1")]
    print("%d of %d programs behave the same" % (sum(r[1] == "ok" for r in results), len(results)))
    return 1 if bad or not any(r[1] == "ok" for r in results) else 0


if __name__ == "__main__":
    sys.exit(main())
