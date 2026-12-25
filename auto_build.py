#!/usr/bin/env python3
"""Run `pio run`. If a header is missing, find its library, add it and retry."""
import json, os, re, subprocess, sys, urllib.parse, urllib.request

REGISTRY = "https://api.registry.platformio.org/v3/search"
MISSING = re.compile(r"fatal error: ([^\s:]+\.(?:h|hpp)): No such file or directory")
MAX_FIXES = 6


def norm(text):
    return re.sub(r"[^a-z0-9]", "", re.sub(r"library|arduino", "", text.lower()))


def search(query):
    url = REGISTRY + "?" + urllib.parse.urlencode({"query": query, "sort": "popularity"})
    req = urllib.request.Request(url, headers={"User-Agent": "cloud-compile-sandbox"})
    with urllib.request.urlopen(req, timeout=20) as res:
        return json.load(res).get("items", [])


def choose(header, platform, curated, search_fn=search):
    """Return (dependency or None, suggestions). Only unambiguous picks are automatic."""
    if header in curated:
        return curated[header], []
    base = f'type:library header:"{header}"'
    items = search_fn(f"{base} framework:arduino platform:{platform}") or search_fn(base)
    ids = [f"{i['owner']['username']}/{i['name']}" for i in items]
    stem = norm(header.rsplit(".", 1)[0])
    for ident, item in zip(ids, items):
        if norm(item["name"]) == stem:
            return ident, ids[:5]
    return (ids[0] if len(ids) == 1 else None), ids[:5]


def add_dependency(ini, dep):
    """Add dep to lib_deps in the first [env:...] section."""
    lines = ini.rstrip("\n").split("\n")
    start = next((i for i, l in enumerate(lines) if l.strip().startswith("[env:")), None)
    if start is None:
        raise ValueError("platformio.ini has no [env:...] section")
    end = next((i for i in range(start + 1, len(lines)) if lines[i].startswith("[")), len(lines))
    for i in range(start + 1, end):
        m = re.match(r"lib_deps\s*=\s*(.*)$", lines[i])
        if m:
            first = m.group(1).strip()
            new = ["lib_deps ="]
            if first:
                new += ["    " + p.strip() for p in first.split(",") if p.strip()]
            lines[i:i + 1] = new + ["    " + dep]
            break
    else:
        lines[end:end] = ["lib_deps =", "    " + dep]
    return "\n".join(lines) + "\n"


def run_pio(log):
    proc = subprocess.Popen(["pio", "run"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, errors="replace")
    output = []
    for line in proc.stdout:
        sys.stdout.write(line)
        log.write(line)
        output.append(line)
    return proc.wait(), "".join(output)


def main():
    auto_fix = os.environ.get("AUTO_FIX", "true") == "true"
    try:
        with open("platformio.ini", encoding="utf-8") as f:
            # custom_auto_fix = false in platformio.ini turns the library auto-fix off.
            if re.search(r"^\s*custom_auto_fix\s*=\s*(false|0|no|off)\b", f.read(), re.I | re.M):
                auto_fix = False
    except OSError:
        pass
    with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "library-map.json"), encoding="utf-8") as f:
        curated = json.load(f)
    tried = set()
    with open("compilation.log", "w", encoding="utf-8") as log:
        def say(msg):
            print(msg)
            log.write(msg + "\n")

        while True:
            code, output = run_pio(log)
            if code == 0:
                return 0
            match = MISSING.search(output)
            if not (auto_fix and match):
                return code
            header = match.group(1)
            if header in tried or len(tried) >= MAX_FIXES:
                say(f"[auto-fix] Stopped: could not resolve {header}. Add its library to lib_deps.")
                return code
            tried.add(header)
            with open("platformio.ini", encoding="utf-8") as f:
                ini = f.read()
            platform = re.search(r"^\s*platform\s*=\s*([\w-]+)", ini, re.M)
            try:
                dep, options = choose(header, platform.group(1) if platform else "espressif32", curated)
            except Exception as exc:
                say(f"[auto-fix] Registry lookup failed for {header}: {exc}")
                return code
            if not dep or dep.lower() in ini.lower():
                say(f"[auto-fix] No safe automatic choice for {header}. Candidates: {', '.join(options) or 'none'}")
                return code
            say(f"[auto-fix] {header} is missing. Adding {dep} and rebuilding.")
            with open("platformio.ini", "w", encoding="utf-8") as f:
                f.write(add_dependency(ini, dep))


if __name__ == "__main__":
    sys.exit(main())
